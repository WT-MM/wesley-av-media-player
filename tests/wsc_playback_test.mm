// WSC playback (WAM_ENABLE_WSC): generated streams through the production
// path -- the Matroska source (raw .wsc through its synthesized view, and
// V_WSC Matroska with PCM audio), the decode lane's software WSC stage, the
// export feed and ffmpeg -- checked against the frames that were encoded.
//
//   wam_wsc_playback_test FFMPEG FFPROBE FIXTURE_DIR
//
// The frames are synthesized here and encoded in process through the codec's
// own C ABI, so nothing but ffmpeg/ffprobe (for the export) is external. The
// fixture directory keeps wsc-av.mkv and wsc-clip.wsc for the QuickLook check
// registered beside this test.

#include "jobs.hpp"
#include "media/media_container_probe.hpp"
#include "media/media_container_routing.hpp"
#include "media/wsc_stream.hpp"
#include "platform/macos/matroska_media_source.hpp"
#include "platform/macos/software_wsc_decoder.hpp"
#include "platform/macos/video_decode_lane.hpp"
#include "support/ebml_builder.hpp"
#include "support/expect.hpp"

#include "wsc.h"

#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace wam::macos;
using namespace wam::media;
using Pixels = std::vector<std::uint8_t>;

// ---------------------------------------------------------------------------
// Synthetic screen content and its encoding.
// ---------------------------------------------------------------------------

struct Clip {
  unsigned width, height, channels, fpsNum, fpsDen, keyint, frames;
  bool hybrid{false};  // v3 with hardware-HEVC regions actually enabled
  std::vector<Pixels> source;
  Bytes header;
  std::vector<Bytes> records;
  std::vector<bool> keys;
  Bytes trailer;  // index + end marker
};

// A gradient desktop, a window that slides one tile row per frame, and a
// "text" block whose glyph noise changes every fifth frame: motion, solid,
// palette and intra tiles all occur.
Pixels makeFrame(const Clip& clip, unsigned index) {
  Pixels frame(std::size_t{clip.width} * clip.height * clip.channels);
  std::uint32_t seed = 0x9E3779B9U * (index / 5 + 1);
  for (unsigned y = 0; y < clip.height; ++y) {
    for (unsigned x = 0; x < clip.width; ++x) {
      std::uint8_t* p = &frame[(std::size_t{y} * clip.width + x) * clip.channels];
      p[0] = static_cast<std::uint8_t>(x * 3 + y);
      p[1] = static_cast<std::uint8_t>(y * 2);
      p[2] = 0x40;
      const unsigned wx = (index * 2) % (clip.width - 16), wy = index % (clip.height - 12);
      if (x >= wx && x < wx + 16 && y >= wy && y < wy + 12) p[0] = p[1] = p[2] = 0xFF;
      if (x >= 4 && x < 28 && y + 9 >= clip.height && y + 1 < clip.height) {
        seed = seed * 1664525U + 1013904223U;
        p[0] = p[1] = p[2] = (seed >> 24) & 1 ? 0x10 : 0xE0;
      }
      if (clip.channels == 4) p[3] = static_cast<std::uint8_t>(x ^ y);
    }
  }
  return frame;
}

Bytes toBytes(const std::uint8_t* data, std::size_t size) {
  Bytes out(size);
  std::memcpy(out.data(), data, size);
  return out;
}

// version 0 is the codec's default (v2); nearDelta > 0 (v2 only) lets the
// encoder use near-lossless tiles whose error is at most nearDelta.
// v3 hybrid content: a static "document" (flat page, text-like glyph rows)
// with a 128x96 "video in a window" -- a moving gradient with grain, the kind
// of natural content the encoder hands to hardware HEVC.
Pixels makeHybridFrame(const Clip& clip, unsigned index) {
  Pixels frame(std::size_t{clip.width} * clip.height * clip.channels);
  for (unsigned y = 0; y < clip.height; ++y) {
    for (unsigned x = 0; x < clip.width; ++x) {
      std::uint8_t* p = &frame[(std::size_t{y} * clip.width + x) * clip.channels];
      const bool glyph = (y % 12) < 7 && ((x * 7 + (y / 12) * 13) % 11) < 4 && x % 64 < 56;
      p[0] = p[1] = p[2] = glyph ? 0x20 : 0xF4;
      if (x >= 96 && x < 224 && y >= 48 && y < 144) {
        std::uint32_t h = (x * 73856093U) ^ (y * 19349663U) ^ (index * 83492791U);
        h ^= h >> 13;
        const int grain = int(h % 7) - 3;
        // Smooth, moving colour fields: natural content, not chroma edges.
        const double u = (x + 3.0 * index) / 11.0, v = (y + 2.0 * index) / 13.0;
        p[0] = std::uint8_t(std::clamp(int(128 + 70 * std::sin(u)) + grain, 0, 255));
        p[1] = std::uint8_t(std::clamp(int(128 + 70 * std::cos(v)) + grain, 0, 255));
        p[2] = std::uint8_t(std::clamp(int(128 + 50 * std::sin(u + v)) + grain, 0, 255));
      }
      if (clip.channels == 4) p[3] = 0xFF;
    }
  }
  return frame;
}

Clip encodeClip(unsigned width, unsigned height, unsigned channels, unsigned fpsNum,
                unsigned keyint, unsigned frames, unsigned version = 0,
                unsigned nearDelta = 0, bool hybrid = false) {
  Clip clip{width, height, channels, fpsNum, 1, keyint, frames, false, {}, {}, {}, {}, {}};
  wsc_stream_info info;
  wsc_stream_info_default(&info);
  info.width = width;
  info.height = height;
  info.channels = channels;
  info.fps_num = fpsNum;
  info.fps_den = 1;
  info.keyint = keyint;
  info.version = version;
  info.near_delta = nearDelta;
  wsc_encoder_config config;
  wsc_encoder_config_default(&config);
  wsc_encoder* encoder = wsc_encoder_new(&info, &config);
  REQUIRE(encoder != nullptr);
  // A generous region budget: the test is about the pipeline, not the rate.
  if (hybrid) clip.hybrid = wsc_encoder_enable_regions(encoder, 1.0) == 0;
  std::size_t size = 0;
  const std::uint8_t* header = wsc_encoder_header(encoder, &size);
  REQUIRE(header != nullptr && size == wsc::kStreamHeaderBytes);
  clip.header = toBytes(header, size);
  for (unsigned i = 0; i < frames; ++i) {
    clip.source.push_back(hybrid ? makeHybridFrame(clip, i) : makeFrame(clip, i));
    const std::uint8_t* record =
        wsc_encoder_encode(encoder, clip.source.back().data(), clip.source.back().size(), 0, &size);
    REQUIRE(record != nullptr);
    clip.records.push_back(toBytes(record, size));
    std::uint32_t payload = 0;
    int key = 0;
    REQUIRE(wsc_frame_header(record, size, &payload, &key) == 0);
    clip.keys.push_back(key != 0);
  }
  const std::uint8_t* trailer = wsc_encoder_finish(encoder, &size);
  REQUIRE(trailer != nullptr);
  clip.trailer = toBytes(trailer, size);
  wsc_encoder_free(encoder);
  return clip;
}

Bytes rawFile(const Clip& clip, bool withIndex) {
  Bytes out = clip.header;
  for (const auto& record : clip.records) append(out, record);
  if (withIndex) append(out, clip.trailer);
  return out;
}

void writeFile(const std::filesystem::path& path, const Bytes& bytes) {
  std::ofstream(path, std::ios::binary)
      .write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

// Matroska: V_WSC track 1 and 16-bit stereo PCM track 2 at 48 kHz, one audio
// block per video frame, a Cluster per key frame, Cues for every Cluster.
constexpr unsigned kAudioRate = 48000;
Bytes matroskaFile(const Clip& clip) {
  const std::uint64_t frameMs = 1000 / clip.fpsNum;  // 25 fps -> 40 ms exactly
  // Two 20 ms PCM blocks per 40 ms frame: the source caps a block at 1024.
  const unsigned audioFrames = kAudioRate / clip.fpsNum / 2;
  Bytes info;
  append(info, uintElement(0x2AD7B1, 1'000'000));
  append(info, doubleElement(0x4489, double(clip.frames * frameMs)));
  Bytes video;
  append(video, uintElement(0xB0, clip.width));
  append(video, uintElement(0xBA, clip.height));
  Bytes vtrack;
  append(vtrack, uintElement(0xD7, 1));
  append(vtrack, uintElement(0x73C5, 1));
  append(vtrack, uintElement(0x83, 1));
  append(vtrack, uintElement(0x9C, 0));
  append(vtrack, uintElement(0x23E383, frameMs * 1'000'000));
  append(vtrack, asciiElement(0x86, "V_WSC"));
  append(vtrack, element(0x63A2, clip.header));
  append(vtrack, element(0xE0, video));
  Bytes audio;
  append(audio, doubleElement(0xB5, double(kAudioRate)));
  append(audio, uintElement(0x9F, 2));
  append(audio, uintElement(0x6264, 16));
  Bytes atrack;
  append(atrack, uintElement(0xD7, 2));
  append(atrack, uintElement(0x73C5, 2));
  append(atrack, uintElement(0x83, 2));
  append(atrack, uintElement(0x9C, 0));
  append(atrack, asciiElement(0x86, "A_PCM/INT/LIT"));
  append(atrack, element(0xE1, audio));
  Bytes tracks = element(0xAE, vtrack);
  append(tracks, element(0xAE, atrack));

  Bytes segment = element(0x1549A966, info);
  append(segment, element(0x1654AE6B, tracks));
  struct Cue { std::uint64_t time, cluster, relative; };
  std::vector<Cue> cues;
  std::uint64_t audioSample = 0;
  auto block = [](unsigned track, std::int16_t relative, bool key, const Bytes& payload) {
    Bytes b{std::byte(0x80 | track), std::byte(std::uint16_t(relative) >> 8),
            std::byte(std::uint16_t(relative) & 0xFF), key ? std::byte{0x80} : std::byte{0}};
    append(b, payload);
    return element(0xA3, b);
  };
  for (unsigned first = 0; first < clip.frames;) {
    unsigned end = first + 1;
    while (end < clip.frames && !clip.keys[end]) ++end;
    const std::uint64_t base = first * frameMs;
    Bytes cluster = uintElement(0xE7, base);
    const std::uint64_t relative = cluster.size();
    for (unsigned i = first; i < end; ++i) {
      const auto tick = static_cast<std::int16_t>(i * frameMs - base);
      append(cluster, block(1, tick, clip.keys[i], clip.records[i]));
      for (int half = 0; half < 2; ++half) {
        Bytes pcm;
        for (unsigned s = 0; s < audioFrames; ++s, ++audioSample) {
          const auto v = static_cast<std::int16_t>(std::lround(
              8000.0 * std::sin(2.0 * M_PI * 440.0 * double(audioSample) / kAudioRate)));
          for (int c = 0; c < 2; ++c) {
            pcm.push_back(std::byte(std::uint16_t(v) & 0xFF));
            pcm.push_back(std::byte(std::uint16_t(v) >> 8));
          }
        }
        append(cluster, block(2, static_cast<std::int16_t>(tick + half * frameMs / 2), true, pcm));
      }
    }
    cues.push_back({base, segment.size(), relative});
    append(segment, element(0x1F43B675, cluster));
    first = end;
  }
  Bytes cuesPayload;
  for (const Cue& cue : cues) {
    Bytes positions;
    append(positions, uintElement(0xF7, 1));
    append(positions, uintElement(0xF1, cue.cluster));
    append(positions, uintElement(0xF0, cue.relative));
    Bytes point = uintElement(0xB3, cue.time);
    append(point, element(0xB7, positions));
    append(cuesPayload, element(0xBB, point));
  }
  append(segment, element(0x1C53BB6B, cuesPayload));
  Bytes file = ebmlHeader();
  append(file, element(0x18538067, segment));
  return file;
}

// ---------------------------------------------------------------------------
// The decode side: source -> lane -> a sink that keeps every frame.
// ---------------------------------------------------------------------------

struct Frame {
  CMTime pts;
  OSType format;
  Pixels bytes;  // BGRA rows packed, or NV12 luma only
};

struct Sink final : DecodedFrameSink {
  std::vector<Frame> frames;
  FrameEnqueueResult enqueue(FrameLease lease, std::string*) override {
    CVPixelBufferRef buffer = lease.pixelBuffer();
    CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
    Frame frame{lease.timing().presentationTime, CVPixelBufferGetPixelFormatType(buffer), {}};
    const std::size_t width = CVPixelBufferGetWidth(buffer), height = CVPixelBufferGetHeight(buffer);
    const bool bgra = frame.format == kCVPixelFormatType_32BGRA;
    const auto* base = static_cast<const std::uint8_t*>(
        bgra ? CVPixelBufferGetBaseAddress(buffer) : CVPixelBufferGetBaseAddressOfPlane(buffer, 0));
    const std::size_t stride =
        bgra ? CVPixelBufferGetBytesPerRow(buffer) : CVPixelBufferGetBytesPerRowOfPlane(buffer, 0);
    const std::size_t row = width * (bgra ? 4 : 1);
    for (std::size_t y = 0; y < height; ++y)
      frame.bytes.insert(frame.bytes.end(), base + y * stride, base + y * stride + row);
    CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
    frames.push_back(std::move(frame));
    return FrameEnqueueResult::Accepted;
  }
  void endOfStream(std::uint64_t) override {}
  void flush(std::uint64_t) noexcept override {}
};

// The largest per-channel |presented - source| over a frame, or -1 when the
// frame is not a same-size opaque BGRA surface.
int maximumError(const Frame& frame, const Pixels& source, unsigned channels) {
  if (frame.format != kCVPixelFormatType_32BGRA || frame.bytes.size() / 4 != source.size() / channels)
    return -1;
  int worst = 0;
  for (std::size_t p = 0; p < frame.bytes.size() / 4; ++p) {
    const std::uint8_t* s = &source[p * channels];
    const std::uint8_t* d = &frame.bytes[p * 4];
    if (d[3] != 0xFF) return -1;
    for (int c = 0; c < 3; ++c) worst = std::max(worst, std::abs(int(d[c]) - int(s[2 - c])));
  }
  return worst;
}

bool sameAsSource(const Frame& frame, const Pixels& source, unsigned channels) {
  return maximumError(frame, source, channels) == 0;
}

struct Decoded {
  std::vector<Frame> frames;
  std::vector<bool> decodeOnly;
  std::vector<std::string> rejections;  // one entry per sample, "" = accepted
  std::size_t audioSamples{0};
  std::uint64_t audioFrames{0};
  std::string failure;
  bool exhausted{false};
};

Decoded decodeAll(MatroskaMediaSource& source, MediaGeneration generation,
                  const MediaTrackDescriptor& track, VideoDecoderOutputInterop interop) {
  Decoded result;
  Sink sink;
  VideoDecodeLane lane(VideoDecoderOptions{.outputInterop = interop});
  std::string error;
  require(lane.configure(videoStreamConfigurationFor(track, generation), sink, &error),
          "lane configure: " + error);
  for (int step = 0; step < 10000; ++step) {
    auto read = source.readNext(generation);
    if (auto* sample = std::get_if<MediaSample>(&read)) {
      if (sample->kind != MediaSampleKind::EncodedVideo) {
        ++result.audioSamples;
        result.audioFrames += sample->decodedAudioFrames;
        continue;
      }
      const auto payload = sample->payload.borrowNative<NativePayloadKind::CoreMediaSampleBuffer>();
      REQUIRE(payload);
      auto buffer = static_cast<CMSampleBufferRef>(const_cast<void*>(payload->opaqueAddress()));
      error.clear();
      const auto submitted = lane.submitCMSampleBuffer(buffer, generation, &error);
      result.rejections.push_back(submitted == VideoDecodeSubmitResult::Accepted ? "" : error);
      if (submitted == VideoDecodeSubmitResult::Accepted) {
        EXPECT(lane.drainPresentation(generation, nullptr) == VideoDecodeDrainProgress::Progress);
        result.decodeOnly.push_back(sample->decodeOnly);
      }
      continue;
    }
    if (std::holds_alternative<MediaEndOfStream>(read)) continue;
    if (std::holds_alternative<MediaSourceExhausted>(read)) {
      result.exhausted = true;
      break;
    }
    if (auto* failed = std::get_if<MediaSourceFailure>(&read)) result.failure = failed->error;
    break;
  }
  lane.close();
  result.frames = std::move(sink.frames);
  return result;
}

MediaSourceOpenOutcome open(MatroskaMediaSource& source, const std::filesystem::path& path,
                            MediaGeneration generation, bool audio = false) {
  MediaSourceOpenOptions options;
  options.selection.requireVideo = true;
  options.selection.requireAudio = audio;
  REQUIRE(source.armOperation(generation));
  return source.openLocalFile(path, options, generation);
}

const MediaTrackDescriptor* videoTrack(const MediaSourceDescriptor& descriptor) {
  for (const auto& track : descriptor.tracks)
    if (descriptor.selectedVideo && track.id == *descriptor.selectedVideo) return &track;
  return nullptr;
}

CMTime framePts(const Clip& clip, unsigned index, bool oneTickPerFrame) {
  // The raw view's grid: exact 1/fps ticks, or rounded milliseconds.
  return oneTickPerFrame ? CMTimeMake(index, int32_t(clip.fpsNum))
                         : CMTimeMake(std::lround(index * 1000.0 / clip.fpsNum), 1000);
}

// ---------------------------------------------------------------------------

void testRouting() {
  EXPECT(containerBackendForExtension("/x/clip.wsc") == MediaSourceBackendKind::Matroska);
  const std::byte magic[4] = {std::byte{'W'}, std::byte{'S'}, std::byte{'C'}, std::byte{'S'}};
  EXPECT(containerBackendForBytes(magic, "/x/clip.bin") == MediaSourceBackendKind::Matroska);
  EXPECT(mediaCodecFacts(MediaCodec::Wsc).coreMediaType ==
         static_cast<std::uint32_t>(kWamVideoCodecTypeWsc));
  const auto grid = wsc::tickGridFor(30, 1);
  EXPECT(grid && !grid->oneTickPerFrame && grid->tickOfFrame(1) == 33 && grid->tickOfFrame(2) == 67);
  const auto exact = wsc::tickGridFor(25, 1);
  EXPECT(exact && exact->oneTickPerFrame && exact->timestampScaleNanoseconds == 40'000'000);
  EXPECT(!wsc::tickGridFor(3000, 1));
}

// Raw .wsc: bit-exact sequential decode, exact timing and duration, with and
// without the trailer index; and accurate seeks that equal sequential decode.
void testRaw(const Clip& clip, const std::filesystem::path& directory, const char* name,
             bool oneTickPerFrame) {
  for (const bool indexed : {true, false}) {
    const auto path = directory / (std::string(name) + (indexed ? ".wsc" : "-noindex.wsc"));
    writeFile(path, rawFile(clip, indexed));
    MatroskaMediaSource source;
    const auto opened = open(source, path, 1);
    require(opened.status == MediaSourceOpenStatus::Ready, "raw open: " + opened.error);
    const MediaTrackDescriptor* track = videoTrack(*opened.descriptor);
    REQUIRE(track != nullptr);
    EXPECT(track->codec == MediaCodec::Wsc);
    EXPECT(track->video->codedWidth == clip.width && track->video->codedHeight == clip.height);
    const CMTime end = framePts(clip, clip.frames, oneTickPerFrame);
    EXPECT(compareMediaTime(opened.descriptor->duration,
                            MediaTime{end.value, end.timescale}) == MediaTimeOrder::Equal);
    const auto decoded = decodeAll(source, 1, *track, VideoDecoderOutputInterop::DisplayLayer);
    require(decoded.failure.empty(), "raw read: " + decoded.failure);
    EXPECT(decoded.exhausted);
    REQUIRE(decoded.frames.size() == clip.frames);
    for (unsigned i = 0; i < clip.frames; ++i) {
      EXPECT(sameAsSource(decoded.frames[i], clip.source[i], clip.channels));
      EXPECT(CMTimeCompare(decoded.frames[i].pts, framePts(clip, i, oneTickPerFrame)) == 0);
    }
    source.close();
  }

  // Seek: every target lands on the same pixels sequential decode produced.
  const auto path = directory / (std::string(name) + ".wsc");
  MatroskaMediaSource source;
  const auto opened = open(source, path, 1);
  REQUIRE(opened.status == MediaSourceOpenStatus::Ready);
  const MediaTrackDescriptor& track = *videoTrack(*opened.descriptor);
  MediaGeneration generation = 2;
  for (const unsigned target : {clip.frames - 1, 0U, 3U, clip.keyint, clip.keyint + 4, clip.frames / 2}) {
    REQUIRE(source.armOperation(generation));
    const CMTime at = framePts(clip, target, oneTickPerFrame);
    REQUIRE(source.seek({generation, MediaTime{at.value, at.timescale}, MediaSeekMode::Accurate}).accepted);
    const auto decoded = decodeAll(source, generation, track, VideoDecoderOutputInterop::DisplayLayer);
    require(decoded.failure.empty(), "seek read: " + decoded.failure);
    bool found = false;
    for (std::size_t f = 0; f < decoded.frames.size(); ++f) {
      if (CMTimeCompare(decoded.frames[f].pts, at) == 0) {
        found = true;
        EXPECT(!decoded.decodeOnly[f]);
        EXPECT(sameAsSource(decoded.frames[f], clip.source[target], clip.channels));
      } else if (CMTimeCompare(decoded.frames[f].pts, at) < 0) {
        EXPECT(decoded.decodeOnly[f]);  // preroll from the key frame
        if (!decoded.decodeOnly[f])
          std::cerr << name << " target " << target << " frame " << f << " pts "
                    << decoded.frames[f].pts.value << "/" << decoded.frames[f].pts.timescale << '\n';
      }
    }
    EXPECT(found);
    // Decoding started on a key frame at or before the target.
    EXPECT(!decoded.frames.empty() && CMTimeCompare(decoded.frames.front().pts, at) <= 0);
    ++generation;
  }
  source.close();
}

// v2 near-lossless: a stream declaring near_delta = 2 decodes with every
// channel of every pixel within 2 of the source.
void testNearLossless(const Clip& clip, const std::filesystem::path& directory) {
  const auto path = directory / "wsc-near2.wsc";
  writeFile(path, rawFile(clip, true));
  MatroskaMediaSource source;
  const auto opened = open(source, path, 1);
  require(opened.status == MediaSourceOpenStatus::Ready, "near open: " + opened.error);
  const auto decoded =
      decodeAll(source, 1, *videoTrack(*opened.descriptor), VideoDecoderOutputInterop::DisplayLayer);
  REQUIRE(decoded.frames.size() == clip.frames);
  int worst = 0;
  for (unsigned i = 0; i < clip.frames; ++i) {
    const int error = maximumError(decoded.frames[i], clip.source[i], clip.channels);
    EXPECT(error >= 0 && error <= 2);
    worst = std::max(worst, error);
  }
  std::cout << "near_delta=2 stream: maximum channel error " << worst << '\n';
}

// v3 hybrid: the regions travel through WAM's VideoToolbox stage. Outside
// every region the presented frame is bit-exact; inside, it is close to the
// source; a seek equals sequential decode exactly (a WSC key frame carries an
// IDR for every region); and the NV12 route gets the composited frame too.
double psnr(double squaredError, std::size_t samples) {
  return samples == 0 ? 0 : 10.0 * std::log10(255.0 * 255.0 / std::max(squaredError / samples, 1e-9));
}

void testHybrid(const Clip& clip, const std::filesystem::path& path) {
  writeFile(path, rawFile(clip, true));
  if (!clip.hybrid) {
    std::cout << "v3 hybrid: no hardware HEVC encoder, region checks skipped\n";
    return;
  }
  // Region rectangles per frame, from the codec itself.
  std::vector<std::vector<wsc::Region>> regions;
  {
    wsc::Decoder reference;
    REQUIRE(reference.open(clip.header));
    Pixels scratch(reference.info().frameBytes());
    for (const auto& record : clip.records) {
      REQUIRE(reference.decode(record, scratch));
      auto frameRegions = reference.regions();
      for (auto& r : frameRegions) r.accessUnit = {}, r.parameterSets.clear();
      regions.push_back(std::move(frameRegions));
    }
  }
  // The codec's own VideoToolbox client over the same stream, as a yardstick
  // for the region quality this stream carries.
  double codecPsnr = 0;
  {
    wsc::Decoder reference;
    REQUIRE(reference.open(clip.header) && reference.compositeRegionsInCodec());
    Pixels out(reference.info().frameBytes());
    double sq = 0;
    std::size_t n = 0;
    for (unsigned f = 0; f < clip.frames; ++f) {
      REQUIRE(reference.decode(clip.records[f], out));
      if (f < 5) continue;
      for (const auto& r : regions[f])
        for (unsigned y = r.y; y < r.y + r.height; ++y)
          for (unsigned x = r.x; x < r.x + r.width; ++x)
            for (unsigned c = 0; c < 3; ++c) {
              const std::size_t i = (std::size_t{y} * clip.width + x) * clip.channels + c;
              sq += std::pow(double(out[i]) - double(clip.source[f][i]), 2);
              ++n;
            }
    }
    codecPsnr = psnr(sq, n);
  }
  std::size_t regionFrames = 0;
  for (const auto& r : regions) regionFrames += r.empty() ? 0 : 1;
  REQUIRE_DETAIL(regionFrames >= 3, "the encoder found no video region");
  const auto inRegion = [&](unsigned frame, unsigned x, unsigned y) {
    for (const auto& r : regions[frame])
      if (x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height) return true;
    return false;
  };

  MatroskaMediaSource source;
  const auto opened = open(source, path, 1);
  require(opened.status == MediaSourceOpenStatus::Ready, "v3 open: " + opened.error);
  const MediaTrackDescriptor& track = *videoTrack(*opened.descriptor);
  const auto decoded = decodeAll(source, 1, track, VideoDecoderOutputInterop::DisplayLayer);
  for (const auto& rejection : decoded.rejections)
    if (!rejection.empty()) std::cerr << "v3 rejection: " << rejection << '\n';
  REQUIRE(decoded.frames.size() == clip.frames);
  double squared = 0;
  std::size_t samples = 0, outsideMismatches = 0;
  for (unsigned f = 0; f < clip.frames; ++f) {
    const auto& frame = decoded.frames[f];
    REQUIRE(frame.format == kCVPixelFormatType_32BGRA);
    for (unsigned y = 0; y < clip.height; ++y) {
      for (unsigned x = 0; x < clip.width; ++x) {
        const std::uint8_t* s = &clip.source[f][(std::size_t{y} * clip.width + x) * clip.channels];
        const std::uint8_t* d = &frame.bytes[(std::size_t{y} * clip.width + x) * 4];
        if (!inRegion(f, x, y)) {
          outsideMismatches += d[0] != s[2] || d[1] != s[1] || d[2] != s[0];
        } else if (f >= 5) {  // VideoToolbox's real-time rate control converges first
          for (int c = 0; c < 3; ++c) squared += std::pow(double(d[c]) - double(s[2 - c]), 2);
          samples += 3;
        }
      }
    }
  }
  EXPECT(outsideMismatches == 0);
  const double regionPsnr = psnr(squared, samples);
  std::cout << "v3 hybrid: " << regionFrames << " of " << clip.frames
            << " frames carry regions; region PSNR " << regionPsnr
            << " dB (codec's own VideoToolbox client: " << codecPsnr << " dB)\n";
  EXPECT(samples > 0 && regionPsnr > 30.0);
  // And within a dB and a half of the codec's own conversion of the same AUs.
  EXPECT(regionPsnr > codecPsnr - 1.5);

  // Seek to a non-key frame inside a region GOP: identical to sequential.
  const unsigned target = clip.keyint + 4;
  REQUIRE(!regions[target].empty());
  REQUIRE(source.armOperation(2));
  REQUIRE(source.seek({2, MediaTime{target * 1000 / clip.fpsNum, 1000}, MediaSeekMode::Accurate}).accepted);
  const auto seeked = decodeAll(source, 2, track, VideoDecoderOutputInterop::DisplayLayer);
  bool found = false;
  const CMTime at = CMTimeMake(std::lround(target * 1000.0 / clip.fpsNum), 1000);
  for (const auto& frame : seeked.frames)
    if (CMTimeCompare(frame.pts, at) == 0) found = frame.bytes == decoded.frames[target].bytes;
  EXPECT(found);

  // The in-process (NV12) presenters: region luma tracks the source.
  REQUIRE(source.armOperation(3));
  REQUIRE(source.seek({3, MediaTime{0, 1}, MediaSeekMode::Accurate}).accepted);
  const auto nv12 = decodeAll(source, 3, track, VideoDecoderOutputInterop::OpenGL);
  REQUIRE(nv12.frames.size() == clip.frames);
  squared = 0;
  samples = 0;
  for (unsigned f = 5; f < clip.frames; ++f) {
    for (const auto& r : regions[f]) {
      for (unsigned y = r.y; y < r.y + r.height; ++y) {
        for (unsigned x = r.x; x < r.x + r.width; ++x) {
          const std::uint8_t* s = &clip.source[f][(std::size_t{y} * clip.width + x) * clip.channels];
          const int expected = 16 + ((47 * s[0] + 157 * s[1] + 16 * s[2] + 128) >> 8);
          squared += std::pow(double(nv12.frames[f].bytes[std::size_t{y} * clip.width + x]) - expected, 2);
          ++samples;
        }
      }
    }
  }
  EXPECT(samples > 0 && psnr(squared, samples) > 30.0);
  source.close();
}

// Damage: a truncated record chain and a bad header refuse the open with a
// classified failure; a corrupted payload is a Rejected decode with a reason,
// the stage refuses inter frames until the next key frame, and then recovers.
void testDamage(const Clip& clip, const std::filesystem::path& directory) {
  {
    Bytes truncated = rawFile(clip, false);
    truncated.resize(truncated.size() - clip.records.back().size() / 2);
    const auto path = directory / "wsc-truncated.wsc";
    writeFile(path, truncated);
    MatroskaMediaSource source;
    const auto opened = open(source, path, 1);
    EXPECT(opened.status == MediaSourceOpenStatus::Failed);
    EXPECT(opened.refusal == MediaRefusalClass::InvalidContainer);
    EXPECT(opened.error.find("truncated") != std::string::npos);
  }
  {
    Bytes bad = rawFile(clip, true);
    bad[4] = std::byte{0x7F};  // version
    const auto path = directory / "wsc-badheader.wsc";
    writeFile(path, bad);
    MatroskaMediaSource source;
    const auto opened = open(source, path, 1);
    EXPECT(opened.status == MediaSourceOpenStatus::Failed);
    EXPECT(opened.refusal == MediaRefusalClass::InvalidContainer);
  }
  {
    // A record over the player's 8 MiB access-unit cap (a lossless
    // 2560x1440 frame of noise, ~11 MB) is refused cleanly, not truncated.
    Clip noise{2560, 1440, 3, 30, 1, 30, 1, false, {}, {}, {}, {}, {}};
    wsc_stream_info info;
    wsc_stream_info_default(&info);
    info.width = noise.width;
    info.height = noise.height;
    info.version = 2;
    wsc_encoder_config config;
    wsc_encoder_config_default(&config);
    wsc_encoder* encoder = wsc_encoder_new(&info, &config);
    REQUIRE(encoder != nullptr);
    std::size_t size = 0;
    const std::uint8_t* header = wsc_encoder_header(encoder, &size);
    noise.header = toBytes(header, size);
    Pixels frame(std::size_t{noise.width} * noise.height * 3);
    std::uint32_t seed = 1;
    for (auto& v : frame) v = std::uint8_t((seed = seed * 1664525U + 1013904223U) >> 24);
    const std::uint8_t* record = wsc_encoder_encode(encoder, frame.data(), frame.size(), 1, &size);
    REQUIRE(record != nullptr && size > MediaSourceLimits::kHardMaximumVideoSampleBytes);
    noise.records.push_back(toBytes(record, size));
    wsc_encoder_free(encoder);
    const auto path = directory / "wsc-oversized.wsc";
    writeFile(path, rawFile(noise, false));
    MatroskaMediaSource source;
    const auto opened = open(source, path, 1);
    std::string failure;
    if (opened.status == MediaSourceOpenStatus::Ready) {
      const auto decoded = decodeAll(source, 1, *videoTrack(*opened.descriptor),
                                     VideoDecoderOutputInterop::DisplayLayer);
      failure = decoded.failure;
      EXPECT(decoded.frames.empty());
    } else {
      failure = opened.error;
      EXPECT(opened.status == MediaSourceOpenStatus::Failed ||
             opened.status == MediaSourceOpenStatus::Unsupported);
    }
    std::cout << "oversized record (" << size << " bytes): " << failure << '\n';
    EXPECT(!failure.empty());
  }
  {
    // Past the player's 4096x2320 surface envelope (a 5K screen): refused at
    // open with a reason, never decoded.
    Clip big{5120, 2880, 3, 30, 1, 30, 1, false, {}, {}, {}, {}, {}};
    wsc_stream_info info;
    wsc_stream_info_default(&info);
    info.width = big.width;
    info.height = big.height;
    wsc_encoder_config config;
    wsc_encoder_config_default(&config);
    wsc_encoder* encoder = wsc_encoder_new(&info, &config);
    REQUIRE(encoder != nullptr);
    std::size_t size = 0;
    big.header = toBytes(wsc_encoder_header(encoder, &size), size);
    Pixels flat(std::size_t{big.width} * big.height * 3, 0xF0);
    const std::uint8_t* record = wsc_encoder_encode(encoder, flat.data(), flat.size(), 1, &size);
    REQUIRE(record != nullptr);
    big.records.push_back(toBytes(record, size));
    wsc_encoder_free(encoder);
    const auto path = directory / "wsc-5k.wsc";
    writeFile(path, rawFile(big, false));
    MatroskaMediaSource source;
    const auto opened = open(source, path, 1);
    EXPECT(opened.status == MediaSourceOpenStatus::Unsupported);
    EXPECT(opened.error.find("CodedDimensionLimit") != std::string::npos);
  }
  Bytes corrupt = rawFile(clip, true);
  const unsigned damaged = clip.keyint + 2;  // an inter frame
  std::size_t offset = clip.header.size();
  for (unsigned i = 0; i < damaged; ++i) offset += clip.records[i].size();
  REQUIRE(!clip.keys[damaged] && clip.records[damaged].size() > 24);
  corrupt[offset + 22] ^= std::byte{0x5A};
  const auto path = directory / "wsc-corrupt.wsc";
  writeFile(path, corrupt);
  MatroskaMediaSource source;
  const auto opened = open(source, path, 1);
  REQUIRE(opened.status == MediaSourceOpenStatus::Ready);
  const auto decoded =
      decodeAll(source, 1, *videoTrack(*opened.descriptor), VideoDecoderOutputInterop::DisplayLayer);
  REQUIRE(decoded.rejections.size() == clip.frames);
  for (unsigned i = 0; i < clip.frames; ++i) {
    const bool inDamagedGop = i >= damaged && i < 2 * clip.keyint;
    EXPECT(decoded.rejections[i].empty() == !inDamagedGop);
  }
  EXPECT(decoded.rejections[damaged].find("WSC decoder rejected a frame record") != std::string::npos);
  EXPECT(decoded.rejections[damaged + 1].find("key frame") != std::string::npos);
  REQUIRE(decoded.frames.size() == clip.frames - (2 * clip.keyint - damaged));
  EXPECT(sameAsSource(decoded.frames.back(), clip.source.back(), clip.channels));
}

// Matroska with audio: both tracks selected, audio flows beside bit-exact
// video, and the in-process (NV12) presenter path decodes the same samples.
void testMatroskaWithAudio(const Clip& clip, const std::filesystem::path& path) {
  writeFile(path, matroskaFile(clip));
  MatroskaMediaSource source;
  const auto opened = open(source, path, 1, true);
  require(opened.status == MediaSourceOpenStatus::Ready, "mkv open: " + opened.error);
  const auto& descriptor = *opened.descriptor;
  REQUIRE(descriptor.selectedAudio.has_value());
  for (const auto& track : descriptor.tracks)
    if (track.id == *descriptor.selectedAudio) EXPECT(track.codec == MediaCodec::Pcm);
  EXPECT(compareMediaTime(descriptor.duration, MediaTime{clip.frames, int32_t(clip.fpsNum)}) ==
         MediaTimeOrder::Equal);
  const MediaTrackDescriptor& video = *videoTrack(descriptor);
  auto decoded = decodeAll(source, 1, video, VideoDecoderOutputInterop::DisplayLayer);
  require(decoded.failure.empty(), "mkv read: " + decoded.failure);
  REQUIRE(decoded.frames.size() == clip.frames);
  for (unsigned i = 0; i < clip.frames; ++i)
    EXPECT(sameAsSource(decoded.frames[i], clip.source[i], clip.channels));
  EXPECT(decoded.audioSamples > 0);

  // Seek through the file's Cues, then the NV12 view of the same stream.
  REQUIRE(source.armOperation(2));
  const unsigned target = clip.keyint + 3;
  REQUIRE(source.seek({2, MediaTime{target, int32_t(clip.fpsNum)}, MediaSeekMode::Accurate}).accepted);
  decoded = decodeAll(source, 2, video, VideoDecoderOutputInterop::DisplayLayer);
  bool found = false;
  for (const auto& frame : decoded.frames)
    if (CMTimeCompare(frame.pts, CMTimeMake(target, int32_t(clip.fpsNum))) == 0)
      found = sameAsSource(frame, clip.source[target], clip.channels);
  EXPECT(found);
  EXPECT(decoded.audioSamples > 0);
  REQUIRE(source.armOperation(3));
  REQUIRE(source.seek({3, MediaTime{0, 1}, MediaSeekMode::Accurate}).accepted);
  decoded = decodeAll(source, 3, video, VideoDecoderOutputInterop::OpenGL);
  REQUIRE(decoded.frames.size() == clip.frames);
  EXPECT(decoded.frames[0].format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
  // The sliding window is white: BT.709 video-range Y 235.
  const unsigned wx = 0, wy = 0;
  EXPECT(decoded.frames[0].bytes[wy * clip.width + wx + 1] == 235);
  source.close();
}

std::string capture(const std::string& command) {
  std::string out;
  if (FILE* pipe = popen(command.c_str(), "r")) {
    char buffer[256];
    while (fgets(buffer, sizeof buffer, pipe)) out += buffer;
    pclose(pipe);
  }
  return out;
}

std::string quote(const std::filesystem::path& path) { return "'" + path.string() + "'"; }

// Export: decoded frames piped to ffmpeg, through the app's job runner.
int exportClip(const std::string& ffmpeg, const std::filesystem::path& input,
               const std::filesystem::path& output, double in, double out) {
  const auto source = wsc::probeExportSource(input);
  REQUIRE(source.has_value());
  wam::EditOptions options;
  options.input = input;
  options.output = output;
  options.in_seconds = in;
  options.out_seconds = out;
  options.format = wam::ExportFormat::Mp4H264;
  options.raw_video = wam::RawVideoInput{
      int(source->info.width), int(source->info.height),
      source->info.channels == 4 ? "rgba" : "rgb24",
      std::to_string(source->info.fpsNumerator) + "/" + std::to_string(source->info.fpsDenominator),
      !source->rawFile};
  wam::BackgroundJob job;
  REQUIRE(job.start("wsc export", wam::buildExportProcess(ffmpeg, options),
                    [input](int fd, const std::function<bool()>& stopped) {
                      std::string error;
                      const int code = wsc::writeRawFrames(
                          input, fd,
                          [](const void* c) noexcept {
                            return (*static_cast<const std::function<bool()>*>(c))();
                          },
                          &stopped, &error);
                      if (code != 0 && code != EPIPE) std::cerr << "feed: " << error << '\n';
                      return code;
                    }));
  job.wait();
  return job.exitCode();
}

void testExport(const std::string& ffmpeg, const std::string& ffprobe, const Clip& clip,
                const std::filesystem::path& mkv, const Clip& rawClip,
                const std::filesystem::path& raw, const std::filesystem::path& directory) {
  const auto fromMkv = directory / "wsc-export-av.mp4";
  EXPECT(exportClip(ffmpeg, mkv, fromMkv, 0, 0) == 0);
  const std::string videoFrames =
      capture("'" + ffprobe + "' -v error -count_frames -select_streams v:0 -show_entries "
              "stream=nb_read_frames,width,height -of csv=p=0 " + quote(fromMkv));
  EXPECT(videoFrames == std::to_string(clip.width) + "," + std::to_string(clip.height) + "," +
                            std::to_string(clip.frames) + "\n");
  EXPECT(capture("'" + ffprobe + "' -v error -select_streams a:0 -show_entries stream=codec_type "
                 "-of csv=p=0 " + quote(fromMkv)) == "audio\n");

  // A trimmed raw export: ffmpeg stops reading at the out point, which is
  // success, not a broken pipe.
  const auto fromRaw = directory / "wsc-export-trim.mp4";
  const double fps = rawClip.fpsNum;
  EXPECT(exportClip(ffmpeg, raw, fromRaw, 4 / fps, 12 / fps) == 0);
  const std::string trimmed =
      capture("'" + ffprobe + "' -v error -count_frames -select_streams v:0 -show_entries "
              "stream=nb_read_frames -of csv=p=0 " + quote(fromRaw));
  EXPECT(trimmed == "8\n");
  if (trimmed != "8\n") std::cerr << "trimmed export frames: " << trimmed;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 4) {
    std::cerr << "usage: wam_wsc_playback_test FFMPEG FFPROBE FIXTURE_DIR\n";
    return 2;
  }
  const std::filesystem::path directory = argv[3];
  std::filesystem::create_directories(directory);
  testRouting();
  // 30 fps (rounded millisecond grid), RGB, even size; then 25 fps (one tick
  // per frame), RGBA, odd size.
  const Clip rgb = encodeClip(96, 64, 3, 30, 10, 45);
  const Clip rgba = encodeClip(33, 17 + 12, 4, 25, 7, 20);
  testRaw(rgb, directory, "wsc-clip", false);
  testRaw(rgba, directory, "wsc-rgba", true);
  // Bitstream v1 still plays (the default above is v2).
  testRaw(encodeClip(96, 64, 3, 30, 10, 45, 1), directory, "wsc-v1", false);
  testNearLossless(encodeClip(96, 64, 3, 30, 10, 45, 2, 2), directory);
  const Clip hybrid = encodeClip(320, 192, 3, 30, 10, 120, 3, 0, true);
  testHybrid(hybrid, directory / "wsc-v3.wsc");
  testDamage(rgb, directory);
  const Clip av = encodeClip(96, 64, 3, 25, 10, 40);
  const auto mkv = directory / "wsc-av.mkv";
  testMatroskaWithAudio(av, mkv);
  testExport(argv[1], argv[2], av, mkv, rgb, directory / "wsc-clip.wsc", directory);
  // A v3 export: the feed composites the regions in the codec.
  if (hybrid.hybrid) {
    const auto out = directory / "wsc-export-v3.mp4";
    EXPECT(exportClip(argv[1], directory / "wsc-v3.wsc", out, 0, 0) == 0);
    EXPECT(capture("'" + std::string(argv[2]) +
                   "' -v error -count_frames -select_streams v:0 -show_entries "
                   "stream=nb_read_frames -of csv=p=0 " + quote(out)) ==
           std::to_string(hybrid.frames) + "\n");
  }
  if (failures == 0) std::cout << "WSC playback: ok\n";
  return failures == 0 ? 0 : 1;
}
