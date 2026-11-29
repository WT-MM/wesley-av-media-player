#pragma once

#include "editor/timeline.hpp"
#include "jobs.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Compiles a Timeline into ONE ffmpeg invocation, as an argument list (never
// a shell string), for the existing BackgroundJob / staging-file machinery.
// Pure: no file is read or written here. Two shapes:
//
//  * Stream copy through the concat demuxer, when the MkvCopy preset is
//    chosen and every clip can be copied exactly: one video track, no gaps,
//    no audio-track clips, every source with identical stream parameters,
//    starting at time zero, and every cut on a keyframe (cuts that end
//    mid-source also need a source without B-frames, so the packet at the
//    out point is the keyframe itself). The caller writes `concat_list` to
//    the path it named.
//  * Otherwise a filter_complex re-encode: each clip is its own seeked input,
//    conformed to the project's size and frame rate, cut by exact frame and
//    sample counts, gaps filled with black and silence, concatenated, with
//    audio-track clips delayed into place and mixed over the result.
namespace wam::editor {

// What ffprobe says about one source. Only stream copy needs the signatures
// and keyframes; a re-encode plans from the Timeline's Media alone.
struct SourceFacts {
  Ticks duration = 0;
  bool has_video = false;
  bool has_audio = false;
  int width = 0;
  int height = 0;
  FrameRate video_rate{0, 1};
  std::string video_signature;
  std::string audio_signature;
  bool b_frames = true;
  bool zero_start = false;
  std::int64_t video_time_base_num = 0;
  std::int64_t video_time_base_den = 0;
  std::int64_t video_start_pts = 0;
  // Video keyframe times, sorted; only times exactly representable in ticks.
  std::vector<Ticks> keyframes;
  // A title card: its picture, rasterized by the app at the output size
  // (RGBA PNG with alpha). The preview shows this same file.
  std::filesystem::path image;
};

// `ffprobe` invocations whose stdout parseStreamProbe / parseKeyframeProbe
// read: stream parameters (fast, header only) and the video keyframe list
// (reads every packet header, decodes nothing).
[[nodiscard]] ProcessCommand buildStreamProbe(const std::filesystem::path& ffprobe,
                                              const std::filesystem::path& input);
[[nodiscard]] ProcessCommand buildKeyframeProbe(const std::filesystem::path& ffprobe,
                                                const std::filesystem::path& input);
// ffprobe's `-of flat` output. nullopt (with `error`) when it names no usable
// video or audio stream or no duration.
[[nodiscard]] std::optional<SourceFacts> parseStreamProbe(std::string_view flat,
                                                          std::string* error = nullptr);
// ffprobe's `csv=p=0` packet list ("pts,flags" per line), interpreted with the
// time base parseStreamProbe found. Returns how many keyframes were kept.
std::size_t parseKeyframeProbe(std::string_view csv, SourceFacts& facts);
// "3.000000" -> ticks, exactly (floor at the tick). nullopt for anything else.
[[nodiscard]] std::optional<Ticks> decimalSecondsToTicks(std::string_view text);

// The bin entry a probe describes (the id is assigned by Project::addMedia).
[[nodiscard]] Media mediaFromFacts(std::string path, const SourceFacts& facts);

struct ExportPlan {
  // Empty on success; otherwise why nothing can be exported.
  std::string error;
  ProcessCommand command;
  bool stream_copy = false;
  // For the MkvCopy preset when it had to re-encode: the first reason.
  std::string copy_refusal;
  // The concat demuxer's list file contents (stream copy only).
  std::string concat_list;
  // What the output will hold: its length and, for a re-encode, the exact
  // number of video frames.
  Ticks duration = 0;
  std::int64_t video_frames = 0;
};

using FactsByMedia = std::map<std::uint32_t, SourceFacts>;
// A `.cube` file per clip with colour effects (by clip id), made from the
// Rust core's LUT (wam_color_lut); the export applies it with lut3d.
using LutsByClip = std::map<std::uint32_t, std::filesystem::path>;
// A keyed clip property at clip-relative time `at`, in the property's own
// units (the static field when it has no keys) -- the Rust core's eval.
[[nodiscard]] double keyedAt(const Clip& clip, KeyParam param, Ticks at);
// The same as an FFmpeg expression of `var` (seconds since the clip's
// start), each value multiplied by `factor`; empty when the property has no
// keys.
[[nodiscard]] std::string keyedExpression(const Clip& clip, KeyParam param, const std::string& var, double factor);

// Writes `effects`' colour grade as a 33^3 `.cube` file (atomically: beside,
// then renamed). False with `error` set on failure.
bool writeColourLut(const ClipEffects& effects, const std::filesystem::path& path, std::string* error = nullptr);

// The editor's output presets. The first four are the player's formats;
// the rest are the editor's own (docs/EDITOR.md, "Export presets").
enum class TimelinePreset : int {
  H264 = 0, Hevc = 1, Vp9 = 2, Copy = 3,
  YouTube1080 = 4,  // H.264 1920x1080, YouTube's recommended bitrate and GOP
  YouTube2160 = 5,  // H.264 3840x2160
  ProRes = 6,       // ProRes 422 HQ, 10-bit 4:2:2, PCM, .mov
  AudioAac = 7,     // sound only: AAC .m4a
  AudioWav = 8,     // sound only: 16-bit PCM .wav
  Gif = 9,          // 15 fps, 640 wide, palette-optimised; at most 30 s
};
inline constexpr int kTimelinePresets = 10;
inline constexpr Ticks kMaximumGifTicks = Ticks{30} * kTicksPerSecond;
[[nodiscard]] const char* timelinePresetExtension(TimelinePreset preset);
[[nodiscard]] ExportPlan planTimelineExport(const Timeline& timeline, const FactsByMedia& facts, TimelinePreset preset,
                                            const std::filesystem::path& ffmpeg, const std::filesystem::path& output,
                                            const std::filesystem::path& concat_list_path, const LutsByClip& luts = {});

// The player-format entry (GIF there is refused: use TimelinePreset::Gif).
[[nodiscard]] ExportPlan planExport(const Timeline& timeline, const FactsByMedia& facts,
                                    ExportFormat format,
                                    const std::filesystem::path& ffmpeg,
                                    const std::filesystem::path& output,
                                    const std::filesystem::path& concat_list_path,
                                    const LutsByClip& luts = {});

// Re-encoded audio is conformed to this rate and to stereo.
inline constexpr std::int64_t kExportSampleRate = 48000;

}  // namespace wam::editor
