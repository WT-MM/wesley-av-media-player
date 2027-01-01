#include "platform/macos/avfoundation_cursor_reader.hpp"

#include "platform/macos/core_media_carriage.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace wam::macos {
namespace {

// A batch ends at whichever comes first. Half a second keeps the decoder fed
// across a slow read; the bytes bound what a high bitrate holds in memory.
constexpr double kBatchSeconds = 0.5;
constexpr std::size_t kBatchBytes = 4U * 1024U * 1024U;
constexpr std::size_t kBatchSamples = 64;
// Two samples this close in the file are read at once, with what lies between
// them: usually the other track's samples.
constexpr std::int64_t kReadThroughBytes = 64 * 1024;
constexpr std::size_t kPacketsPerBuffer = 8;

struct Sample {
  std::int64_t offset{0};
  std::size_t bytes{0};
  CMSampleTimingInfo timing{};
  bool sync{false};
  std::size_t block{0};
};

// An edit that begins inside a picture shows only the rest of it.
void cutToEdit(CMSampleTimingInfo& timing, CMTime editStart) noexcept {
  const CMTime end = CMTimeAdd(timing.presentationTimeStamp, timing.duration);
  if (CMTimeCompare(timing.presentationTimeStamp, editStart) < 0 &&
      CMTimeCompare(end, editStart) > 0) {
    timing.presentationTimeStamp = editStart;
    timing.duration = CMTimeSubtract(end, editStart);
  }
}

bool sameFile(NSURL* a, NSString* path) {
  return [a.path isEqualToString:path] ||
         [a.URLByResolvingSymlinksInPath.path
             isEqualToString:[NSURL fileURLWithPath:path].URLByResolvingSymlinksInPath.path];
}

struct Block {
  explicit Block(CMBlockBufferRef owned) noexcept : value(owned) {}
  Block(Block&& other) noexcept
      : value(std::exchange(other.value, nullptr)), begin(other.begin), data(other.data) {}
  Block& operator=(Block&&) = delete;
  ~Block() {
    if (value != nullptr) {
      CFRelease(value);
    }
  }
  CMBlockBufferRef value{nullptr};
  std::int64_t begin{0};
  const std::byte* data{nullptr};
};

}  // namespace

struct AVFoundationCursorReader::State {
  std::mutex mutex;
  std::condition_variable changed;
  // Under `mutex`.
  std::deque<ScopedSampleBuffer> ready;
  std::size_t batch{0};
  bool reading{false};
  bool ended{false};
  std::string error;

  std::atomic<bool> cancelled{false};
  dispatch_queue_t queue{nil};
  // Used only by the read in progress, of which there is one at a time.
  std::shared_ptr<media::StableFileReader> file;
  Track track;

  ~State() { CFRelease(track.format); }

  // The next batch's samples. A file cut short ends its tracks at the cut, as
  // an asset reader has it.
  [[nodiscard]] std::vector<Sample> plan(bool* last, std::string* failure) {
    std::vector<Sample> samples;
    std::size_t bytes = 0;
    double seconds = 0;
    do {
      const AVSampleCursorStorageRange place = track.first.currentSampleStorageRange;
      if (place.offset < 0 || place.length <= 0 ||
          place.length > static_cast<std::int64_t>(
                             media::MediaSourceLimits::kHardMaximumVideoSampleBytes)) {
        *failure = "MP4 sample table is not usable";
        break;
      }
      const std::uint64_t left =
          file->size() - std::min(file->size(), static_cast<std::uint64_t>(place.offset));
      if (static_cast<std::uint64_t>(place.length) > left) {
        *last = true;
        break;
      }
      Sample& sample = samples.emplace_back();
      sample.offset = place.offset;
      sample.bytes = static_cast<std::size_t>(place.length);
      sample.timing = {track.first.currentSampleDuration, track.first.presentationTimeStamp,
                       track.first.decodeTimeStamp};
      if (track.video) {
        cutToEdit(sample.timing, track.editStart);
        sample.sync = track.first.currentSampleSyncInfo.sampleIsFullSync;
      } else {
        sample.timing.decodeTimeStamp = kCMTimeInvalid;
      }
      bytes += sample.bytes;
      seconds += CMTimeGetSeconds(sample.timing.duration);
      *last = [track.first stepInDecodeOrderByCount:1] != 1;
    } while (!*last && !cancelled.load(std::memory_order_acquire) &&
             samples.size() < kBatchSamples && bytes < kBatchBytes && seconds < kBatchSeconds);
    return samples;
  }

  // Reads the samples' bytes in as few reads as their places allow.
  [[nodiscard]] bool read(std::vector<Sample>& samples, std::vector<Block>& blocks,
                          std::string* failure) {
    for (std::size_t first = 0; first < samples.size();) {
      const std::int64_t begin = samples[first].offset;
      std::int64_t end = begin;
      std::size_t next = first;
      for (; next < samples.size(); ++next) {
        const Sample& sample = samples[next];
        if (sample.offset < end || sample.offset - end > (next == first ? 0 : kReadThroughBytes)) {
          break;
        }
        end = sample.offset + static_cast<std::int64_t>(sample.bytes);
        samples[next].block = blocks.size();
      }
      CMBlockBufferRef block = nullptr;
      std::span<std::byte> destination;
      if (cancelled.load(std::memory_order_acquire) ||
          !allocateSampleBlock(static_cast<std::size_t>(end - begin), "MP4", &block,
                               &destination, failure)) {
        return false;
      }
      Block& held = blocks.emplace_back(block);
      held.begin = begin;
      held.data = destination.data();
#if defined(WAM_NATIVE_TEST_SEAMS)
      if (const auto hook = cursorReadHookForTesting.load()) {
        hook();
      }
#endif
      if (!file->readAt(static_cast<std::uint64_t>(begin), destination)) {
        *failure = "MP4 sample could not be read";
        return false;
      }
      first = next;
    }
    return true;
  }

  [[nodiscard]] bool build(std::span<const Sample> samples, const std::vector<Block>& blocks,
                           ScopedSampleBuffer* out, std::string* failure) {
    const auto source = [&](const Sample& sample) {
      return static_cast<std::size_t>(sample.offset - blocks[sample.block].begin);
    };
    CMBlockBufferRef block = nullptr;
    if (track.video) {
      const Sample& sample = samples.front();
      if (CMBlockBufferCreateWithBufferReference(
              kCFAllocatorDefault, blocks[sample.block].value, source(sample), sample.bytes, 0,
              &block) != noErr) {
        *failure = "MP4 sample block could not be referenced";
        return false;
      }
      CompressedSampleShape shape;
      shape.timing = sample.timing;
      shape.sizes = &sample.bytes;
      shape.videoKeyFrame = sample.sync;
      return buildCompressedSampleBuffer(block, track.format, shape, "MP4", out, failure);
    }
    // Packets lie apart in the file, and the converter wants one span.
    std::vector<std::size_t> sizes;
    std::vector<CMSampleTimingInfo> timings;
    std::size_t total = 0;
    for (const Sample& sample : samples) {
      sizes.push_back(sample.bytes);
      timings.push_back(sample.timing);
      total += sample.bytes;
    }
    std::span<std::byte> destination;
    if (!allocateSampleBlock(total, "MP4", &block, &destination, failure)) {
      return false;
    }
    std::byte* to = destination.data();
    for (const Sample& sample : samples) {
      std::memcpy(to, blocks[sample.block].data + source(sample), sample.bytes);
      to += sample.bytes;
    }
    CMSampleBufferRef created = nullptr;
    const auto count = static_cast<CMItemCount>(samples.size());
    const OSStatus status = CMSampleBufferCreateReady(
        kCFAllocatorDefault, block, track.format, count, count, timings.data(), count,
        sizes.data(), &created);
    CFRelease(block);
    if (status != noErr || created == nullptr) {
      *failure = "MP4 audio sample buffer creation failed";
      return false;
    }
    out->reset(created);
    return true;
  }

  void readBatch() {
    std::vector<ScopedSampleBuffer> built;
    std::string failure;
    bool last = false;
    @autoreleasepool {
      try {
        std::vector<Sample> samples = plan(&last, &failure);
        std::vector<Block> blocks;
        bool good = failure.empty() && read(samples, blocks, &failure);
        const std::size_t step = track.video ? 1 : kPacketsPerBuffer;
        for (std::size_t at = 0; good && at < samples.size(); at += step) {
          ScopedSampleBuffer buffer;
          good = build(std::span(samples).subspan(at, std::min(step, samples.size() - at)),
                       blocks, &buffer, &failure);
          if (good) {
            built.push_back(std::move(buffer));
          }
        }
      } catch (...) {  // memory, or an Objective-C exception from a bad table
        failure = "MP4 samples could not be prepared";
      }
    }
    std::lock_guard lock(mutex);
    batch = built.size();
    for (auto& buffer : built) {
      ready.push_back(std::move(buffer));
    }
    error = std::move(failure);
    ended = last;
    reading = false;
    changed.notify_all();
  }
};

AVFoundationCursorReader::AVFoundationCursorReader(std::shared_ptr<State> state) noexcept
    : state_(std::move(state)) {}

AVFoundationCursorReader::~AVFoundationCursorReader() { cancel(); }

std::unique_ptr<AVFoundationCursorReader> AVFoundationCursorReader::create(
    const Track& track, std::shared_ptr<media::StableFileReader> file,
    const std::filesystem::path& path) {
  NSURL* storage = track.first.currentChunkStorageURL;
  const AVSampleCursorStorageRange place = track.first.currentSampleStorageRange;
  if (track.first == nil || track.format == nullptr || file == nullptr ||
      !storage.isFileURL || place.offset < 0 || place.length <= 0 ||
      static_cast<std::uint64_t>(place.length) > file->size() ||
      static_cast<std::uint64_t>(place.offset) >
          file->size() - static_cast<std::uint64_t>(place.length) ||
      !sameFile(storage, @(path.c_str()))) {
    return nullptr;
  }
  auto state = std::make_shared<State>();
  state->track = track;
  CFRetain(track.format);
  state->file = std::move(file);
  state->queue = dispatch_queue_create(
      "WAM.cursor.read", dispatch_queue_attr_make_with_qos_class(
                             DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
  return std::unique_ptr<AVFoundationCursorReader>(
      new AVFoundationCursorReader(std::move(state)));
}

AVFoundationCopiedSample AVFoundationCursorReader::next() {
  AVFoundationCopiedSample result;
  const std::shared_ptr<State> state = state_;
  std::unique_lock lock(state->mutex);
  for (;;) {
    if (state->cancelled.load(std::memory_order_acquire)) {
      result.status = AVFoundationSampleReadStatus::Cancelled;
      return result;
    }
    if (!state->reading && !state->ended && state->error.empty() &&
        state->ready.size() <= state->batch / 2) {
      state->reading = true;
      dispatch_async(state->queue, ^{ state->readBatch(); });
    }
    if (!state->ready.empty()) {
      result.sample = state->ready.front().release();
      state->ready.pop_front();
      result.status = AVFoundationSampleReadStatus::Sample;
      return result;
    }
    if (!state->error.empty()) {
      result.error = state->error;
      return result;
    }
    if (state->ended) {
      result.status = AVFoundationSampleReadStatus::EndOfStream;
      return result;
    }
    state->changed.wait(lock);
  }
}

void AVFoundationCursorReader::cancel() noexcept {
  std::lock_guard lock(state_->mutex);
  state_->cancelled.store(true, std::memory_order_release);
  state_->changed.notify_all();
}

}  // namespace wam::macos
