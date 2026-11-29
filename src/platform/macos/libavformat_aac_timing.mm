#include "platform/macos/libavformat_aac_timing.hpp"
#include "platform/macos/avfoundation_media_support.hpp"
#import <AVFoundation/AVFoundation.h>
#include <vector>
#include <algorithm>

// Serves an AVURLAsset's byte requests from a SeekableByteReader, so the
// edit-list proofs below can read a network source's moov through the same
// validated, identity-checked reader that playback uses.
@interface WAMReaderResourceLoader : NSObject <AVAssetResourceLoaderDelegate>
@end
@implementation WAMReaderResourceLoader {
  std::shared_ptr<wam::media::SeekableByteReader> _reader;
}
- (instancetype)initWithReader:(std::shared_ptr<wam::media::SeekableByteReader>)reader {
  if ((self = [super init])) _reader = std::move(reader);
  return self;
}
- (BOOL)resourceLoader:(AVAssetResourceLoader*)loader
    shouldWaitForLoadingOfRequestedResource:(AVAssetResourceLoadingRequest*)request {
  const std::uint64_t size = _reader->size();
  if (AVAssetResourceLoadingContentInformationRequest* info = request.contentInformationRequest) {
    info.contentType = @"public.mpeg-4";
    info.contentLength = static_cast<long long>(size);
    info.byteRangeAccessSupported = YES;
  }
  if (AVAssetResourceLoadingDataRequest* data = request.dataRequest) {
    const long long start = data.requestedOffset;
    long long remaining = data.requestsAllDataToEndOfResource ? static_cast<long long>(size) - start
                                                              : data.requestedLength;
    if (start < 0 || remaining < 0 || static_cast<std::uint64_t>(start) > size) {
      [request finishLoadingWithError:[NSError errorWithDomain:NSPOSIXErrorDomain code:EINVAL userInfo:nil]];
      return YES;
    }
    remaining = std::min<long long>(remaining, static_cast<long long>(size) - start);
    std::vector<std::byte> chunk(1u << 20);
    for (long long offset = start; remaining > 0;) {
      const auto count = static_cast<std::size_t>(std::min<long long>(remaining, static_cast<long long>(chunk.size())));
      if (!_reader->readAt(static_cast<std::uint64_t>(offset), std::span(chunk).first(count))) {
        [request finishLoadingWithError:[NSError errorWithDomain:NSPOSIXErrorDomain code:EIO userInfo:nil]];
        return YES;
      }
      [data respondWithData:[NSData dataWithBytes:chunk.data() length:count]];
      offset += static_cast<long long>(count);
      remaining -= static_cast<long long>(count);
    }
  }
  [request finishLoading];
  return YES;
}
@end

namespace wam::macos {
namespace {
// The asset for `path`, or for the reader when one is given. The loader must
// outlive the asset's loading, so it is returned alongside it.
AVURLAsset* assetFor(const std::filesystem::path& path,
                     const std::shared_ptr<media::SeekableByteReader>& reader,
                     WAMReaderResourceLoader** loader, dispatch_queue_t* queue) {
  if (!reader) return [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:@(path.c_str())] options:nil];
  AVURLAsset* asset = [AVURLAsset URLAssetWithURL:[NSURL URLWithString:@"wamkit-reader://source/media.mp4"] options:nil];
  *loader = [[WAMReaderResourceLoader alloc] initWithReader:reader];
  *queue = dispatch_queue_create("WAMKit.reader-resource-loader", DISPATCH_QUEUE_SERIAL);
  [asset.resourceLoader setDelegate:*loader queue:*queue];
  return asset;
}
}  // namespace

AVURLAsset* readerBackedAsset(std::shared_ptr<media::SeekableByteReader> reader, id* keepAlive) {
  WAMReaderResourceLoader* loader = nil;
  dispatch_queue_t queue = nil;
  AVURLAsset* asset = assetFor({}, reader, &loader, &queue);
  *keepAlive = @[ loader, queue ];
  return asset;
}

std::optional<LibavformatAacEdit> inspectLibavformatAacEdit(
    const std::filesystem::path& path, int trackId,
    std::shared_ptr<media::SeekableByteReader> reader) {
  @autoreleasepool {
    WAMReaderResourceLoader* loader = nil;
    dispatch_queue_t queue = nil;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    AVURLAsset* asset = assetFor(path, reader, &loader, &queue);
    AVAssetTrack* track = [asset trackWithTrackID:trackId];
    NSArray<AVAssetTrackSegment*>* segments = track.segments;
#pragma clang diagnostic pop
    const auto mapping = track ? singleMediaEditMapping(segments) : std::nullopt;
    if (!mapping) return {};
    const auto& m = *mapping;
    const auto end = CMTimeAdd(m.target.start,m.target.duration);
    if (!CMTIME_IS_NUMERIC(end) || (end.flags & kCMTimeFlags_HasBeenRounded)) return {};
    return LibavformatAacEdit{{m.target.start.value,m.target.start.timescale},{end.value,end.timescale}};
  }
}

// Open-worker-only proof. Do not infer AAC priming from a negative demux PTS:
// CoreMedia may add encoder priming to the container edit (fragmented MOV),
// whereas ordinary MOV already includes it. Empty edits, multiple edits,
// retiming and packet origins not witnessed here keep the named refusal.
std::optional<LibavformatAacTiming> proveLibavformatAacTiming(
    const std::filesystem::path& path, int trackId,
    const media::LibavformatCursor::Packet& packet,
    std::shared_ptr<media::SeekableByteReader> reader) {
  @autoreleasepool {
    const auto frame = media::exactAudioFrameIndex(packet.pts,48000);
    if (!frame || (*frame != -64 && *frame != -2112) ||
        packet.skipStart != -*frame || packet.skipEnd ||
        packet.bytes.empty() || packet.bytes.size() > 65536)
      return {};
    WAMReaderResourceLoader* loader = nil;
    dispatch_queue_t queue = nil;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    AVURLAsset* asset = assetFor(path, reader, &loader, &queue);
    AVAssetTrack* track = [asset trackWithTrackID:trackId];
    NSArray<AVAssetTrackSegment*>* segments = track.segments;
#pragma clang diagnostic pop
    if (!track || ![track.mediaType isEqualToString:AVMediaTypeAudio] ||
        segments.count != 1 || segments.firstObject.empty)
      return {};
    const auto mapping = segments.firstObject.timeMapping;
    const auto exact = [](CMTime t) {
      return CMTIME_IS_NUMERIC(t) && t.epoch == 0 &&
             !(t.flags & kCMTimeFlags_HasBeenRounded);
    };
    if (!exact(mapping.source.start) || !exact(mapping.target.start) ||
        !exact(mapping.source.duration) || !exact(mapping.target.duration) ||
        CMTimeCompare(mapping.source.start, CMTimeMake(2112,48000)) != 0 ||
        CMTimeCompare(mapping.target.start, kCMTimeZero) != 0 ||
        CMTimeCompare(mapping.source.duration, kCMTimeZero) <= 0 ||
        CMTimeCompare(mapping.source.duration, mapping.target.duration) != 0)
      return {};
    NSError* error = nil;
    AVAssetReader* reader = [AVAssetReader assetReaderWithAsset:asset error:&error];
    AVAssetReaderTrackOutput* output = [AVAssetReaderTrackOutput
        assetReaderTrackOutputWithTrack:track outputSettings:nil];
    if (!reader || ![reader canAddOutput:output]) return {};
    [reader addOutput:output];
    if (![reader startReading]) return {};
    CMSampleBufferRef first = [output copyNextSampleBuffer];
    std::optional<LibavformatAacTiming> result;
    if (first) {
      const auto pts = CMSampleBufferGetPresentationTimeStamp(first);
      const auto trimValue = CMGetAttachment(first,
          kCMSampleBufferAttachmentKey_TrimDurationAtStart, nullptr);
      const auto trim = trimValue && CFGetTypeID(trimValue)==CFDictionaryGetTypeID()
          ? CMTimeMakeFromDictionary(static_cast<CFDictionaryRef>(trimValue))
          : kCMTimeInvalid;
      const auto trimFrames = CMTimeConvertScale(trim,48000,kCMTimeRoundingMethod_Default);
      const auto expectedTrim = *frame == -64 ? 2176 : 2112;
      const auto duration = media::exactAudioFrameIndex(
          {mapping.target.duration.value,mapping.target.duration.timescale},48000);
      // CoreMedia's extra trim beyond the segment's 2112-frame media start
      // shortens its output interval by the same amount (64 frames when the demux
      // origin is -64, otherwise zero).
      const auto extraTrim = expectedTrim - 2112;
      const auto block = CMSampleBufferGetDataBuffer(first);
      const auto size = CMSampleBufferGetSampleSize(first,0);
      std::vector<std::byte> bytes(packet.bytes.size());
      if (exact(pts) && CMTimeCompare(pts,kCMTimeZero)==0 &&
          exact(trimFrames) && trimFrames.value==expectedTrim &&
          duration && *duration > extraTrim &&
          size==bytes.size() && block &&
          CMBlockBufferCopyDataBytes(block,0,size,bytes.data())==noErr &&
          std::equal(bytes.begin(),bytes.end(),packet.bytes.begin())) {
        // A later batch must state the same displacement in output timing;
        // the first batch's output stamp is clamped to zero by its trim.
        CMSampleBufferRef next = [output copyNextSampleBuffer];
        if (next) {
          const auto input = CMSampleBufferGetPresentationTimeStamp(next);
          const auto presented = CMSampleBufferGetOutputPresentationTimeStamp(next);
          if (exact(input) && exact(presented) &&
              CMTimeCompare(CMTimeSubtract(input,presented),trimFrames)==0)
            result = LibavformatAacTiming{{-expectedTrim,48000},{*frame,48000},
                {*duration-extraTrim,48000}};
          CFRelease(next);
        }
      }
      CFRelease(first);
    }
    [reader cancelReading];
    return result;
  }
}
} // namespace wam::macos
