// An MP4's sound times as its own table gives them, in runs, against the walk over
// every packet that AVFoundation offers: the same packets in the same runs, or
// no answer, where the source then takes that walk.
#include "media/aac_packet_timeline.hpp"

#import <AVFoundation/AVFoundation.h>
#include <array>
#include <cstdio>
#include <cstring>

using namespace wam::media;

int main(int argc, char** argv) {
  @autoreleasepool {
    int failures = 0, tabled = 0, walked = 0;
    for (int i = 1; i < argc; ++i) {
      AVURLAsset* asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:@(argv[i])] options:nil];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
      NSArray<AVAssetTrack*>* tracks = [asset tracksWithMediaType:AVMediaTypeAudio];
      for (AVAssetTrack* track in tracks) {
        const auto* format = CMAudioFormatDescriptionGetStreamBasicDescription(
            (__bridge CMAudioFormatDescriptionRef)track.formatDescriptions.firstObject);
#pragma clang diagnostic pop
        if (format == nullptr || format->mFormatID != kAudioFormatMPEG4AAC) continue;
        const auto rate = static_cast<std::uint32_t>(format->mSampleRate);
        auto want = std::make_shared<AacPacketTimeline>(rate);
        AVSampleCursor* cursor = [track makeSampleCursorAtFirstSampleInDecodeOrder];
        bool complete = cursor != nil;
        do {
          const CMTime pts = cursor.presentationTimeStamp, duration = cursor.currentSampleDuration;
          complete = complete && want->append({pts.value, pts.timescale}, {duration.value, duration.timescale});
        } while (complete && [cursor stepInDecodeOrderByCount:1] == 1);
        const auto file = StableFileReader::open(argv[i]);
        std::array<std::byte, 512> memory;  // less than a long table
        fmp4::Window window(*file, memory);
        const auto got = tabledAacTimeline(window, file->size(), static_cast<std::uint32_t>(track.trackID), rate, {});
        bool same = true;
        if (got) {
          ++tabled;
          same = complete && got->size() == want->size() && got->runCount() == want->runCount() &&
                 compareMediaTime(got->lastStamp(), want->lastStamp()) == MediaTimeOrder::Equal;
          same = same && got->finish() == want->finish();
          for (std::size_t k = 0; same && k < got->size(); ++k) {
            same = got->packet(k).start == want->packet(k).start && got->packet(k).duration == want->packet(k).duration;
          }
        } else {
          ++walked;
        }
        failures += !same;
        const char* name = std::strrchr(argv[i], '/');
        std::printf("%s track %d: %s, %zu packets in %zu runs%s\n", name ? name + 1 : argv[i], track.trackID,
                    got ? "from its table" : "left to the walk", want->size(), want->runCount(), same ? "" : " DIFFERS");
      }
    }
    std::printf("%d from their tables, %d left to the walk, %d different\n", tabled, walked, failures);
    return failures == 0 && tabled != 0 ? 0 : 1;
  }
}
