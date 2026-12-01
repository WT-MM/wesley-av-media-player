#include "editor/export_plan.hpp"

#include "wam_editor_core.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>
#include <unordered_map>

namespace wam::editor {
namespace {

using Wide = __int128;

// round(a * b / c) for non-negative a, b and positive c, without overflow.
std::int64_t mulDivRound(std::int64_t a, std::int64_t b, std::int64_t c) {
  return static_cast<std::int64_t>((Wide{a} * b + c / 2) / c);
}

// Ticks as decimal seconds to the microsecond, rounded down or up. FFmpeg
// keeps time in microseconds (AV_TIME_BASE), so that is the finest a time
// argument can say anyway; which way to round is decided per use below.
std::string micros(Ticks ticks, bool round_up) {
  const Wide scaled = Wide{ticks} * 1'000'000;
  std::int64_t us = static_cast<std::int64_t>(scaled / kTicksPerSecond);
  if (round_up && scaled % kTicksPerSecond != 0) ++us;
  char buffer[32];
  std::snprintf(buffer, sizeof buffer, "%lld.%06lld", static_cast<long long>(us / 1'000'000),
                static_cast<long long>(us % 1'000'000));
  return buffer;
}

template <typename Integer>
bool integer(std::string_view token, Integer* value) {
  if (token.empty()) return false;
  const auto [end, error] = std::from_chars(token.data(), token.data() + token.size(), *value);
  return error == std::errc() && end == token.data() + token.size();
}

bool ratio(std::string_view text, std::int64_t* num, std::int64_t* den) {
  const auto slash = text.find('/');
  return slash != std::string_view::npos && integer(text.substr(0, slash), num) &&
         integer(text.substr(slash + 1), den) && *num > 0 && *den > 0;
}

// pts * num/den seconds as ticks, or nullopt unless exact.
std::optional<Ticks> exactTicks(std::int64_t pts, std::int64_t num, std::int64_t den) {
  if (num <= 0 || den <= 0) return std::nullopt;
  const Wide scaled = Wide{pts} * num * kTicksPerSecond;
  if (scaled % den != 0) return std::nullopt;
  const Wide ticks = scaled / den;
  if (ticks < 0 || ticks > kMaximumTicks) return std::nullopt;
  return static_cast<Ticks>(ticks);
}

// The concat demuxer's quoting: inside '...' everything is literal, so a
// quote is closed, escaped, and reopened.
std::string concatQuote(const std::string& path) {
  std::string result = "'";
  for (const char c : path) {
    if (c == '\'') result += "'\\''";
    else result += c;
  }
  return result + "'";
}

}  // namespace

std::optional<Ticks> decimalSecondsToTicks(std::string_view text) {
  if (text.empty() || text.size() > 32) return std::nullopt;
  const auto dot = text.find('.');
  const std::string_view whole = text.substr(0, dot);
  const std::string_view fraction = dot == std::string_view::npos ? std::string_view() : text.substr(dot + 1);
  std::int64_t seconds = 0;
  if (!integer(whole, &seconds) || seconds < 0 || whole.front() == '-' || whole.front() == '+') return std::nullopt;
  if (dot != std::string_view::npos && fraction.empty()) return std::nullopt;
  if (fraction.size() > 18) return std::nullopt;
  std::int64_t digits = 0;
  std::int64_t scale = 1;
  for (const char c : fraction) {
    if (c < '0' || c > '9') return std::nullopt;
    digits = digits * 10 + (c - '0');
    scale *= 10;
  }
  const Wide ticks = Wide{seconds} * kTicksPerSecond + Wide{digits} * kTicksPerSecond / scale;
  if (ticks > kMaximumTicks) return std::nullopt;
  return static_cast<Ticks>(ticks);
}

ProcessCommand buildStreamProbe(const std::filesystem::path& ffprobe, const std::filesystem::path& input) {
  return ProcessCommand{
      ffprobe,
      {"-v", "error", "-show_entries",
       "format=duration,start_time:stream=index,codec_type,codec_name,profile,width,height,pix_fmt,"
       "sample_aspect_ratio,r_frame_rate,time_base,start_pts,duration_ts,duration,has_b_frames,"
       "sample_rate,channels,channel_layout:stream_disposition=attached_pic",
       "-of", "flat", "-i", detail::pathArgument(input)}};
}

ProcessCommand buildKeyframeProbe(const std::filesystem::path& ffprobe, const std::filesystem::path& input) {
  return ProcessCommand{ffprobe,
                        {"-v", "error", "-select_streams", "v:0", "-show_entries", "packet=pts,flags",
                         "-of", "csv=p=0", "-i", detail::pathArgument(input)}};
}

std::optional<SourceFacts> parseStreamProbe(std::string_view flat, std::string* error) {
  const auto refuse = [error](const char* why) -> std::optional<SourceFacts> {
    if (error != nullptr) *error = why;
    return std::nullopt;
  };
  std::unordered_map<std::string, std::string> values;
  std::size_t begin = 0;
  while (begin < flat.size()) {
    std::size_t end = flat.find('\n', begin);
    if (end == std::string_view::npos) end = flat.size();
    const std::string_view line = flat.substr(begin, end - begin);
    begin = end + 1;
    const auto equals = line.find('=');
    if (equals == std::string_view::npos) continue;
    std::string_view value = line.substr(equals + 1);
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
      value = value.substr(1, value.size() - 2);
    values.emplace(std::string(line.substr(0, equals)), std::string(value));
  }
  const auto get = [&values](const std::string& key) -> std::string {
    const auto found = values.find(key);
    return found == values.end() || found->second == "N/A" ? std::string() : found->second;
  };

  SourceFacts facts;
  int video = -1;
  int audio = -1;
  for (int i = 0; i < 64; ++i) {
    const std::string prefix = "streams.stream." + std::to_string(i) + '.';
    const std::string type = get(prefix + "codec_type");
    if (type.empty() && get(prefix + "index").empty()) break;
    if (type == "video" && video < 0 && get(prefix + "disposition.attached_pic") != "1") video = i;
    if (type == "audio" && audio < 0) audio = i;
  }
  if (video < 0 && audio < 0) return refuse("no video or audio stream");

  const auto streamTicks = [&](int index) -> std::optional<Ticks> {
    const std::string prefix = "streams.stream." + std::to_string(index) + '.';
    std::int64_t num = 0, den = 0, ts = 0;
    if (ratio(get(prefix + "time_base"), &num, &den) && integer(get(prefix + "duration_ts"), &ts) && ts > 0)
      return static_cast<Ticks>(std::min<Wide>(Wide{ts} * num * kTicksPerSecond / den, kMaximumTicks));
    return decimalSecondsToTicks(get(prefix + "duration"));
  };

  std::optional<Ticks> duration;
  if (video >= 0) {
    const std::string p = "streams.stream." + std::to_string(video) + '.';
    facts.has_video = true;
    integer(get(p + "width"), &facts.width);
    integer(get(p + "height"), &facts.height);
    ratio(get(p + "r_frame_rate"), &facts.video_rate.num, &facts.video_rate.den);
    ratio(get(p + "time_base"), &facts.video_time_base_num, &facts.video_time_base_den);
    integer(get(p + "start_pts"), &facts.video_start_pts);
    facts.b_frames = get(p + "has_b_frames") != "0";
    facts.video_signature = get(p + "codec_name") + '|' + get(p + "profile") + '|' + get(p + "width") + 'x' +
                            get(p + "height") + '|' + get(p + "pix_fmt") + '|' + get(p + "sample_aspect_ratio") +
                            '|' + get(p + "r_frame_rate") + '|' + get(p + "time_base");
    duration = streamTicks(video);
  }
  std::int64_t audio_start = 0;
  if (audio >= 0) {
    const std::string p = "streams.stream." + std::to_string(audio) + '.';
    facts.has_audio = true;
    integer(get(p + "start_pts"), &audio_start);
    facts.audio_signature = get(p + "codec_name") + '|' + get(p + "profile") + '|' + get(p + "sample_rate") + '|' +
                            get(p + "channels") + '|' + get(p + "channel_layout") + '|' + get(p + "time_base");
    if (!duration) duration = streamTicks(audio);
  }
  if (!duration || *duration <= 0) duration = decimalSecondsToTicks(get("format.duration"));
  if (!duration || *duration <= 0) return refuse("no duration");
  facts.duration = *duration;
  const auto start = decimalSecondsToTicks(get("format.start_time"));
  facts.zero_start = start && *start == 0 && facts.video_start_pts == 0 && audio_start == 0;
  return facts;
}

std::size_t parseKeyframeProbe(std::string_view csv, SourceFacts& facts) {
  facts.keyframes.clear();
  std::size_t begin = 0;
  while (begin < csv.size()) {
    std::size_t end = csv.find('\n', begin);
    if (end == std::string_view::npos) end = csv.size();
    const std::string_view line = csv.substr(begin, end - begin);
    begin = end + 1;
    const auto comma = line.find(',');
    std::int64_t pts = 0;
    if (comma == std::string_view::npos || comma + 1 >= line.size() || line[comma + 1] != 'K' ||
        !integer(line.substr(0, comma), &pts))
      continue;
    if (const auto ticks = exactTicks(pts - facts.video_start_pts, facts.video_time_base_num,
                                      facts.video_time_base_den))
      facts.keyframes.push_back(*ticks);
  }
  std::sort(facts.keyframes.begin(), facts.keyframes.end());
  facts.keyframes.erase(std::unique(facts.keyframes.begin(), facts.keyframes.end()), facts.keyframes.end());
  return facts.keyframes.size();
}

namespace {
double staticValue(const Clip& clip, KeyParam param) {
  switch (param) {
    case KeyParam::Opacity: return clip.opacity;
    case KeyParam::PosX: return clip.pos_x;
    case KeyParam::PosY: return clip.pos_y;
    case KeyParam::Scale: return clip.scale;
    case KeyParam::Gain: return clip.gain_cdb;
  }
  return 0;
}
struct KeyArrays {
  std::vector<double> ats, values;
  std::vector<std::uint8_t> eases;
};
KeyArrays arrays(const Clip& clip, KeyParam param, double factor) {
  KeyArrays k;
  for (const Keyframe& key : clip.keys[std::size_t(param)]) {
    k.ats.push_back(toSeconds(key.at));
    k.values.push_back(key.value * factor);
    k.eases.push_back(key.ease ? 1 : 0);
  }
  return k;
}
}  // namespace

double keyedAt(const Clip& clip, KeyParam param, Ticks at) {
  const auto& keys = clip.keys[std::size_t(param)];
  if (keys.empty()) return staticValue(clip, param);
  const auto right = std::upper_bound(keys.begin(), keys.end(), at,
                                      [](Ticks t, const Keyframe& key) { return t < key.at; });
  if (right == keys.begin()) return right->value;
  const auto& left = *std::prev(right);
  if (right == keys.end()) return left.value;
  return wam_key_segment(left.value, right->value, double(at - left.at) / double(right->at - left.at), left.ease);
}

std::string keyedExpression(const Clip& clip, KeyParam param, const std::string& var, double factor) {
  if (clip.keys[std::size_t(param)].empty()) return {};
  const KeyArrays k = arrays(clip, param, factor);
  const std::size_t length = wam_keys_expression(k.ats.data(), k.values.data(), k.eases.data(), k.ats.size(),
                                                 var.c_str(), 0.0, nullptr, 0);
  std::string text(length + 1, '\0');
  wam_keys_expression(k.ats.data(), k.values.data(), k.eases.data(), k.ats.size(), var.c_str(), 0.0,
                      reinterpret_cast<std::uint8_t*>(text.data()), text.size());
  text.resize(length);
  return text;
}

bool writeColourLut(const ClipEffects& effects, const std::filesystem::path& path, std::string* error) {
  constexpr std::uint32_t kSize = 33;
  std::vector<float> values(std::size_t{kSize} * kSize * kSize * 3);
  if (!wam_color_lut(effects.exposure_cev, effects.contrast, effects.saturation, effects.temperature, kSize,
                     values.data(), values.size())) {
    if (error) *error = "the colour grade could not be computed";
    return false;
  }
  std::filesystem::path partial = path;
  partial += ".partial";
  {
    std::ofstream out(partial, std::ios::binary | std::ios::trunc);
    out << "LUT_3D_SIZE " << kSize << '\n';
    char line[64];
    for (std::size_t i = 0; i < values.size(); i += 3) {
      std::snprintf(line, sizeof line, "%.6f %.6f %.6f\n", values[i], values[i + 1], values[i + 2]);
      out << line;
    }
    if (!out.good()) {
      if (error) *error = "the colour LUT could not be written";
      return false;
    }
  }
  std::error_code code;
  std::filesystem::rename(partial, path, code);
  if (code && error) *error = code.message();
  return !code;
}

Media mediaFromFacts(std::string path, const SourceFacts& facts) {
  Media media;
  media.path = std::move(path);
  media.duration = facts.duration;
  media.has_video = facts.has_video;
  media.has_audio = facts.has_audio;
  media.width = facts.has_video ? std::clamp(facts.width, 0, 16384) : 0;
  media.height = facts.has_video ? std::clamp(facts.height, 0, 16384) : 0;
  return media;
}

namespace {

// Why the timeline cannot be stream-copied, or empty when it can.
std::string copyRefusal(const Timeline& timeline, const Track& main, const FactsByMedia& facts) {
  for (const Track& track : timeline.tracks)
    if (&track != &main && !track.clips.empty()) return "more than one track has clips";
  if (main.clips.empty()) return "the video track is empty";
  if (!main.transitions.empty()) return "a dissolve needs new pixels";
  if (main.flags.hidden || main.flags.muted) return "a hidden or muted track needs new pixels or sound";
  Ticks at = 0;
  const SourceFacts* first = nullptr;
  for (const Clip& clip : main.clips) {
    if (clip.start != at) return "the video track has a gap";
    at = clip.end();
    const auto found = facts.find(clip.media);
    if (found == facts.end()) return "a source has not been probed";
    const SourceFacts& f = found->second;
    if (timeline.findMedia(clip.media)->isTitle()) return "a title needs new pixels";
    if (clip.speed != kSpeedUnity) return "a speed change needs new pixels";
    if (clip.gain_cdb != 0 || clip.fade_in != 0 || clip.fade_out != 0) return "a gain or fade needs new sound";
    if (clip.effects.any()) return "an effect needs new pixels";
    if (first == nullptr) first = &f;
    if (f.video_signature != first->video_signature || f.audio_signature != first->audio_signature ||
        f.has_audio != first->has_audio)
      return "the sources' stream parameters differ";
    if (!f.zero_start) return "a source does not start at time zero";
    const auto keyframe = [&f](Ticks t) { return std::binary_search(f.keyframes.begin(), f.keyframes.end(), t); };
    if (!keyframe(clip.in)) return "a cut does not start on a keyframe";
    if (clip.out != f.duration && (!keyframe(clip.out) || f.b_frames))
      return "a cut does not end on a keyframe of a source without B-frames";
  }
  if (at != timeline.duration()) return "the timeline is longer than its video track";
  return {};
}

std::string formatRate(FrameRate rate) { return std::to_string(rate.num) + '/' + std::to_string(rate.den); }

// atempo takes 0.5..2 per instance for a clean stretch; 25% and 400% are
// two of them.
std::string tempo(std::int32_t speed) {
  if (speed == kSpeedUnity) return {};
  std::string chain;
  double left = static_cast<double>(speed) / kSpeedUnity;
  while (left < 0.5 || left > 2.0) {
    chain += left < 0.5 ? "atempo=0.5," : "atempo=2,";
    left /= left < 0.5 ? 0.5 : 2.0;
  }
  char buffer[32];
  std::snprintf(buffer, sizeof buffer, "atempo=%.6f,", left);
  return chain + buffer;
}

// The ratio as an exact fraction for setpts.
std::string stretch(std::int32_t speed) {
  if (speed == kSpeedUnity) return {};
  return "*" + std::to_string(kSpeedUnity) + "/" + std::to_string(speed);
}

// A path as a filter-graph option value, single-quoted. Only for paths the
// app made itself (the LUT cache); one with a quote, backslash or colon is
// refused by planExport rather than escaped through two parsers.
bool filterSafe(const std::filesystem::path& path) {
  return path.string().find_first_of("'\\:") == std::string::npos;
}
std::string filterPath(const std::filesystem::path& path) { return "'" + path.string() + "'"; }

// An expression inside a filter option: its commas escaped for the graph
// parser (quoted, the option parser then sees them plain).
std::string commas(const std::string& expr) {
  std::string out;
  for (const char c : expr) {
    if (c == ',') out += "\\,";
    else out += c;
  }
  return out;
}

std::string decibels(std::int32_t cdb) {
  char buffer[32];
  std::snprintf(buffer, sizeof buffer, "%s%d.%02ddB", cdb < 0 ? "-" : "", std::abs(cdb) / 100, std::abs(cdb) % 100);
  return buffer;
}

}  // namespace

const char* timelinePresetExtension(TimelinePreset preset) {
  switch (preset) {
    case TimelinePreset::H264: return exportFormatExtension(ExportFormat::Mp4H264);
    case TimelinePreset::Hevc: return exportFormatExtension(ExportFormat::Mp4Hevc);
    case TimelinePreset::Vp9: return exportFormatExtension(ExportFormat::WebmVp9);
    case TimelinePreset::Copy: return exportFormatExtension(ExportFormat::MkvCopy);
    case TimelinePreset::YouTube1080:
    case TimelinePreset::YouTube2160: return ".mp4";
    case TimelinePreset::ProRes: return ".mov";
    case TimelinePreset::AudioAac: return ".m4a";
    case TimelinePreset::AudioWav: return ".wav";
    case TimelinePreset::Gif: return ".gif";
  }
  return ".mp4";
}

ExportPlan planExport(const Timeline& timeline, const FactsByMedia& facts, ExportFormat format,
                      const std::filesystem::path& ffmpeg, const std::filesystem::path& output,
                      const std::filesystem::path& concat_list_path, const LutsByClip& luts) {
  if (format == ExportFormat::Gif) {
    ExportPlan plan;
    plan.error = "GIF export is not available for timelines.";
    return plan;
  }
  return planTimelineExport(timeline, facts, TimelinePreset(int(format)), ffmpeg, output, concat_list_path, luts);
}

ExportPlan planTimelineExport(const Timeline& requested, const FactsByMedia& facts, TimelinePreset preset,
                              const std::filesystem::path& ffmpeg, const std::filesystem::path& output,
                              const std::filesystem::path& concat_list_path, const LutsByClip& luts) {
  ExportPlan plan;
  if (const std::string why = validate(requested); !why.empty()) {
    plan.error = "The project is not valid: " + why + '.';
    return plan;
  }
  // The YouTube presets conform to their own frame size (every placement
  // is a fraction of the frame, so the composition scales with it).
  Timeline sized = requested;
  if (preset == TimelinePreset::YouTube1080) {
    sized.width = 1920;
    sized.height = 1080;
  } else if (preset == TimelinePreset::YouTube2160) {
    sized.width = 3840;
    sized.height = 2160;
  }
  const Timeline& timeline = sized;
  const ExportFormat format = preset == TimelinePreset::Copy ? ExportFormat::MkvCopy : ExportFormat::Mp4H264;
  if (preset == TimelinePreset::Gif && requested.duration() > kMaximumGifTicks) {
    plan.error = "A GIF can hold at most 30 seconds: mark a shorter range.";
    return plan;
  }
  plan.duration = timeline.duration();
  if (plan.duration <= 0) {
    plan.error = "The timeline is empty.";
    return plan;
  }
  // The first video track is the base sequence; every later video track is
  // overlaid on it in order, the last on top.
  const Track* main = nullptr;
  std::vector<const Track*> overlays;
  for (const Track& track : timeline.tracks) {
    if (track.kind != TrackKind::Video) continue;
    if (main == nullptr)
      main = &track;
    else if (!track.clips.empty())
      overlays.push_back(&track);
  }
  static const Track kNoVideo{TrackKind::Video, {}, {}, 0, {}};
  if (main == nullptr) main = &kNoVideo;
  // Track switches: a hidden video track shows nothing (the base sequence
  // turns black), a muted one -- or, while any track is soloed, one that is
  // not -- is silent. Lock is an editing switch only.
  bool any_solo = false;
  for (const Track& track : timeline.tracks) any_solo |= track.flags.solo;
  const auto audible = [any_solo](const Track& track) {
    return !track.flags.muted && (!any_solo || track.flags.solo);
  };
  // A linked picture's own sound is not used: its sound clip is.
  const auto ownSound = [&timeline](const Clip& clip) {
    return clip.link == 0 && timeline.findMedia(clip.media)->has_audio;
  };
  const auto image = [&facts](const Clip& clip) -> const std::filesystem::path* {
    const auto found = facts.find(clip.media);
    return found == facts.end() || found->second.image.empty() ? nullptr : &found->second.image;
  };
  for (const Track& track : timeline.tracks)
    for (const Clip& clip : track.clips) {
      if (timeline.findMedia(clip.media)->isTitle() && image(clip) == nullptr) {
        plan.error = "A title has not been drawn.";
        return plan;
      }
      if (clip.effects.colour() && (luts.find(clip.id) == luts.end() || !filterSafe(luts.at(clip.id)))) {
        plan.error = "A colour effect has not been prepared.";
        return plan;
      }
    }

  ProcessCommand& command = plan.command;
  command.executable = ffmpeg;
  auto& args = command.arguments;
  args = {"-hide_banner", "-loglevel", "warning", "-nostdin", "-y"};

  if (format == ExportFormat::MkvCopy) {
    plan.copy_refusal = copyRefusal(timeline, *main, facts);
    if (plan.copy_refusal.empty()) {
      plan.stream_copy = true;
      std::string& list = plan.concat_list;
      list = "ffconcat version 1.0\n";
      for (const Clip& clip : main->clips) {
        const Media& media = *timeline.findMedia(clip.media);
        list += "file " + concatQuote(media.path) + '\n';
        // The demuxer seeks BACKWARD to the keyframe at or before the in
        // point, so a rounded in point must not fall below it: round up. It
        // ends at the first packet whose timestamp reaches the out point, so
        // that one must not rise above the keyframe there: round down.
        if (clip.in > 0) list += "inpoint " + micros(clip.in, true) + '\n';
        if (clip.out != facts.at(clip.media).duration) list += "outpoint " + micros(clip.out, false) + '\n';
      }
      args.insert(args.end(), {"-f", "concat", "-safe", "0", "-i", detail::pathArgument(concat_list_path),
                               "-map", "0:v:0?", "-map", "0:a:0?", "-c", "copy", detail::pathArgument(output)});
      return plan;
    }
  }

  // ---- Re-encode -------------------------------------------------------
  // KNOWN CEILING: one decoder per clip, all open at once. Fine for the
  // tens of clips a hand-cut sequence has; hundreds would want rendering in
  // chunks and concatenating those.
  const FrameRate rate = timeline.rate;
  const Ticks frame = rate.frameTicks();
  const std::string size = std::to_string(timeline.width) + ':' + std::to_string(timeline.height);
  // settb=AVTB: every branch in one time base -- xfade refuses to join a
  // clip (1/fps) to a concatenated run (concat's own base) otherwise.
  const std::string conform = "scale=" + size + ":force_original_aspect_ratio=decrease,pad=" + size +
                              ":(ow-iw)/2:(oh-ih)/2,setsar=1,format=yuv420p,settb=AVTB";
  const std::string audio_format =
      "aresample=" + std::to_string(kExportSampleRate) + ",aformat=sample_fmts=fltp:channel_layouts=stereo";
  // Timeline times land on whole frames and whole samples through these, so
  // every segment's length comes from the same boundaries and no rounding
  // can accumulate along the sequence.
  const auto frameAt = [frame](Ticks t) { return mulDivRound(t, 1, frame); };
  const auto sampleAtFrame = [frame](std::int64_t f) {
    return mulDivRound(f * frame, kExportSampleRate, kTicksPerSecond);
  };
  const auto sampleAt = [](Ticks t) { return mulDivRound(t, kExportSampleRate, kTicksPerSecond); };

  std::ostringstream graph;
  int inputs = 0;
  // One seeked input per clip, `lead` frames before its in point (a
  // dissolve's handle). The seek lands a quarter frame early (rounded down),
  // so the frame AT that point survives FFmpeg's accurate seek even when the
  // source's timestamps are rounded (Matroska's milliseconds); the audio
  // then drops exactly that lead.
  // `before`/`after` are timeline time; a clip off normal speed reads
  // proportionally more or less source.
  const auto addInput = [&](const Clip& clip, Ticks before, Ticks after, Ticks* lead) {
    const Media& media = *timeline.findMedia(clip.media);
    if (media.isTitle()) {
      // A still: looped at the project rate for as long as the clip lasts.
      *lead = 0;
      args.insert(args.end(), {"-loop", "1", "-framerate", formatRate(rate), "-t",
                               micros(before + clip.duration() + after + kTicksPerSecond, true), "-i",
                               detail::pathArgument(*image(clip))});
      return inputs++;
    }
    const Ticks from = clip.in - clip.toSource(before);
    const Ticks seek = std::max<Ticks>(0, from - frame / 4);
    const Ticks seek_us = static_cast<Ticks>(Wide{seek} * 1'000'000 / kTicksPerSecond);
    const Ticks seek_floor = static_cast<Ticks>(Wide{seek_us} * kTicksPerSecond / 1'000'000);
    *lead = from - seek_floor;
    if (seek_floor > 0) args.insert(args.end(), {"-ss", micros(seek_floor, false)});
    args.insert(args.end(), {"-t", micros(*lead + clip.toSource(before + clip.duration() + after) + kTicksPerSecond, true),
                             "-i", detail::pathArgument(media.path)});
    return inputs++;
  };

  // `var` (a filter's clock) less `shift`: a clip's own time when its
  // stream starts that far before it.
  const auto shifted = [](const char* var, Ticks shift) {
    return shift == 0 ? std::string(var) : '(' + std::string(var) + '-' + micros(shift, false) + ')';
  };
  // One clip's sound, `samples` long, the clip starting `offset` samples in
  // (a dissolve's handle): from its input (after the seek's lead), stretched
  // to the clip's speed with pitch kept, conformed, then gain and fades --
  // linear ramps, the curve the preview and the Rust fade math use.
  const auto sound = [&](const std::string& in, const Clip& clip, Ticks lead, std::int64_t samples,
                         std::int64_t offset) {
    std::ostringstream chain;
    chain << '[' << in << ":a:0]atrim=start=" << micros(lead, false) << ",asetpts=PTS-STARTPTS," << tempo(clip.speed)
          << audio_format << ",apad,atrim=end_sample=" << samples << ",asetpts=PTS-STARTPTS";
    // Gain keyframes: dB along the keys, per frame of samples.
    const std::string clock = shifted("t", mulDivRound(offset, kTicksPerSecond, kExportSampleRate));
    if (const std::string db = keyedExpression(clip, KeyParam::Gain, clock, 0.01); !db.empty())
      chain << ",volume=eval=frame:volume='pow(10\\,(" << commas(db) << ")/20)'";
    else if (clip.gain_cdb != 0)
      chain << ",volume=" << decibels(clip.gain_cdb);
    if (clip.fade_in > 0)
      chain << ",afade=t=in:ss=" << offset << ":ns=" << std::max<std::int64_t>(1, sampleAt(clip.fade_in)) << ":curve=tri";
    if (clip.fade_out > 0) {
      const std::int64_t n = std::max<std::int64_t>(1, sampleAt(clip.fade_out));
      chain << ",afade=t=out:ss=" << std::max<std::int64_t>(0, offset + sampleAt(clip.duration()) - n) << ":ns=" << n
            << ":curve=tri";
    }
    return chain.str();
  };
  // A clip's picture, `frames` long, the clip starting `shift` in (a
  // dissolve's handle): a title's alpha fades with the clip's fades; video
  // is retimed by its speed.
  const auto picture = [&](const std::string& in, const Clip& clip, std::int64_t frames, Ticks shift) {
    std::ostringstream chain;
    chain << '[' << in << ":v:0]setpts=(PTS-STARTPTS)" << stretch(clip.speed) << ",fps=" << formatRate(rate)
          << ",tpad=stop_mode=clone:stop=-1,trim=end_frame=" << frames << ",setpts=PTS-STARTPTS";
    // The effect stack: crop, flip, rotate (the corners it uncovers are
    // transparent, black once flattened), colour (the Rust LUT).
    const ClipEffects& fx = clip.effects;
    const auto fraction = [](std::int32_t v) { return std::to_string(v / 10000.0); };
    if (fx.crop_l != 0 || fx.crop_t != 0 || fx.crop_r != 0 || fx.crop_b != 0)
      chain << ",crop=w=iw*(1-" << fraction(fx.crop_l) << '-' << fraction(fx.crop_r) << "):h=ih*(1-"
            << fraction(fx.crop_t) << '-' << fraction(fx.crop_b) << "):x=iw*" << fraction(fx.crop_l) << ":y=ih*"
            << fraction(fx.crop_t) << ":exact=1";
    if (fx.flip_h) chain << ",hflip";
    if (fx.flip_v) chain << ",vflip";
    if (fx.rotation_cdeg != 0) {
      char angle[32];
      std::snprintf(angle, sizeof angle, "%.6f", fx.rotation_cdeg / 100.0 * 3.14159265358979323846 / 180.0);
      chain << ",format=rgba,rotate=a=" << angle << ":ow=rotw(" << angle << "):oh=roth(" << angle
            << "):c=black@0";
    }
    if (fx.colour()) chain << ",lut3d=file=" << filterPath(luts.at(clip.id)) << ":interp=tetrahedral";
    if (timeline.findMedia(clip.media)->isTitle()) {
      chain << ",format=yuva420p";
      if (clip.fade_in > 0)
        chain << ",fade=t=in:st=" << micros(shift, false) << ":d=" << micros(clip.fade_in, false) << ":alpha=1";
      if (clip.fade_out > 0)
        chain << ",fade=t=out:st=" << micros(shift + clip.duration() - clip.fade_out, false) << ":d="
              << micros(clip.fade_out, false) << ":alpha=1";
    }
    return chain.str();
  };

  // The base sequence as segments over frame ranges. A clip's range grows
  // by half a dissolve at each side that has one; neighbours then overlap
  // by exactly the dissolve, which xfade/acrossfade consume.
  struct Segment {
    const Clip* clip;        // null: black and silence
    std::int64_t first, last;  // frames [first, last)
    std::int64_t before = 0;   // handle frames before the clip's in point
    std::int64_t after = 0;    // and after its out point
    std::int64_t dissolve = 0; // frames of dissolve INTO this segment
  };
  std::vector<Segment> segments;
  std::int64_t cursor = 0;
  for (std::size_t i = 0; i < main->clips.size(); ++i) {
    const Clip& clip = main->clips[i];
    const std::int64_t a = frameAt(clip.start);
    const std::int64_t b = frameAt(clip.end());
    if (a > cursor) segments.push_back({nullptr, cursor, a});
    if (b > a) segments.push_back({&clip, a, b});
    cursor = std::max(cursor, b);
  }
  const std::int64_t total = std::max(cursor, frameAt(plan.duration));
  if (total > cursor) segments.push_back({nullptr, cursor, total});
  for (std::size_t k = 1; k < segments.size(); ++k) {
    Segment& left = segments[k - 1];
    Segment& right = segments[k];
    if (left.clip == nullptr || right.clip == nullptr) continue;
    const Transition* t = main->transitionAfter(left.clip->id);
    if (t == nullptr) continue;
    const std::int64_t half = std::max<std::int64_t>(1, t->duration / 2 / frame);
    left.after = half;
    left.last += half;
    right.before = half;
    right.first -= half;
    right.dissolve = 2 * half;
  }
  plan.video_frames = total;
  plan.duration = total * frame;
  if (segments.empty()) {
    plan.error = "The timeline is shorter than one frame.";
    return plan;
  }

  const auto emit = [&](const Segment& seg, const std::string& k) {
    const std::string n = std::to_string(seg.last - seg.first);
    const std::string m = std::to_string(sampleAtFrame(seg.last) - sampleAtFrame(seg.first));
    const std::string silence = "anullsrc=r=" + std::to_string(kExportSampleRate) + ":cl=stereo,atrim=end_sample=" + m;
    const std::string black = "color=c=black:s=" + std::to_string(timeline.width) + 'x' +
                              std::to_string(timeline.height) + ":r=" + formatRate(rate) + ",trim=end_frame=" + n;
    if (seg.clip == nullptr) {
      graph << black << ',' << conform << "[v" << k << "];" << silence << "[a" << k << "];";
      return;
    }
    Ticks lead = 0;
    const std::string in = std::to_string(addInput(*seg.clip, seg.before * frame, seg.after * frame, &lead));
    const bool title = timeline.findMedia(seg.clip->media)->isTitle();
    const std::string pic = picture(in, *seg.clip, seg.last - seg.first, seg.before * frame);
    // tpad/apad then trim: exactly N frames and M samples even if the source
    // runs a frame short at its end.
    if (main->flags.hidden)
      graph << black << ',' << conform << "[v" << k << "];";
    else if (title)  // over black
      graph << black << "[b" << k << "];" << pic << "[t" << k << "];[b" << k
            << "][t" << k << "]overlay=format=yuv420," << conform << "[v" << k << "];";
    else
      graph << pic << ',' << conform << "[v" << k << "];";
    if (ownSound(*seg.clip) && audible(*main))
      graph << sound(in, *seg.clip, lead, sampleAtFrame(seg.last) - sampleAtFrame(seg.first),
                     sampleAtFrame(seg.before)) << "[a" << k << "];";
    else
      graph << silence << "[a" << k << "];";
  };
  for (std::size_t k = 0; k < segments.size(); ++k) emit(segments[k], std::to_string(k));

  // Runs without a dissolve are concatenated in one filter; dissolves then
  // fold the runs together. xfade's offset is where the outgoing run's
  // fade starts, in seconds of that run.
  std::string vcur, acur;
  std::int64_t length = 0;  // frames of the folded result so far
  int fold = 0;
  for (std::size_t k = 0; k < segments.size();) {
    std::size_t end = k + 1;
    while (end < segments.size() && segments[end].dissolve == 0) ++end;
    std::string v = "v" + std::to_string(k), a = "a" + std::to_string(k);
    std::int64_t run = 0;
    for (std::size_t j = k; j < end; ++j) run += segments[j].last - segments[j].first;
    if (end - k > 1) {
      for (std::size_t j = k; j < end; ++j) graph << "[v" << j << "][a" << j << ']';
      v = "rv" + std::to_string(k);
      a = "ra" + std::to_string(k);
      graph << "concat=n=" << (end - k) << ":v=1:a=1[" << v << "][" << a << "];";
    }
    if (vcur.empty()) {
      vcur = v;
      acur = a;
      length = run;
    } else {
      const std::int64_t d = segments[k].dissolve;
      const std::string fv = "fv" + std::to_string(fold), fa = "fa" + std::to_string(fold);
      ++fold;
      graph << '[' << vcur << "][" << v << "]xfade=transition=fade:duration=" << micros(d * frame, false)
            << ":offset=" << micros((length - d) * frame, false) << '[' << fv << "];";
      graph << '[' << acur << "][" << a << "]acrossfade=ns="
            << (sampleAtFrame(length) - sampleAtFrame(length - d)) << ":c1=tri:c2=tri[" << fa << "];";
      vcur = fv;
      acur = fa;
      length += run - d;
    }
    k = end;
  }

  // Upper video tracks, in order: each clip conformed with a transparent
  // letterbox, held back to its start by transparent frames, and laid over.
  int mixed = 0;
  int layer = 0;
  // Placement: the clip fits a box `scale` times the frame (even sizes),
  // centred `pos` fractions of the frame off centre; overlay crops anything
  // outside the frame. Opacity scales its alpha. Keyframes are per-frame
  // expressions of the clip's own time (T, t), its stream starting `shift`
  // before the clip (a dissolve's handle).
  const auto placed = [&](const std::string& in, const Clip& clip, std::int64_t frames, Ticks shift) {
    std::ostringstream chain;
    const auto box = [&clip](int side) {
      return std::max<std::int64_t>(2, (std::int64_t{side} * clip.scale / kPlacementUnity) / 2 * 2);
    };
    const std::string scaleKeys = keyedExpression(clip, KeyParam::Scale, shifted("t", shift), 1.0 / kPlacementUnity);
    if (scaleKeys.empty())
      chain << picture(in, clip, frames, shift) << ",scale=" << box(timeline.width) << ':' << box(timeline.height)
            << ":force_original_aspect_ratio=decrease:force_divisible_by=2,setsar=1";
    else
      chain << picture(in, clip, frames, shift) << ",scale=w='max(2\\,2*trunc(" << timeline.width << "*("
            << commas(scaleKeys) << ")/2))':h='max(2\\,2*trunc(" << timeline.height << "*(" << commas(scaleKeys)
            << ")/2))':force_original_aspect_ratio=decrease:force_divisible_by=2:eval=frame,setsar=1";
    if (const std::string alpha = keyedExpression(clip, KeyParam::Opacity, shifted("T", shift), 1.0 / kPlacementUnity);
        !alpha.empty())
      chain << ",format=rgba,geq=r='r(X\\,Y)':g='g(X\\,Y)':b='b(X\\,Y)':a='alpha(X\\,Y)*(" << commas(alpha) << ")'";
    else if (clip.opacity != kPlacementUnity)
      chain << ",format=rgba,colorchannelmixer=aa=" << (clip.opacity / 10000.0);
    chain << ",format=yuva420p";
    return chain.str();
  };
  // The overlay of a placed picture: `origin` is the overlay's time at the
  // clip's start (the position keys' clock).
  const auto overlayAt = [&](const Clip& clip, Ticks origin) {
    std::ostringstream o;
    const std::int64_t dx = std::int64_t{timeline.width} * clip.pos_x / kPlacementUnity;
    const std::int64_t dy = std::int64_t{timeline.height} * clip.pos_y / kPlacementUnity;
    const std::string since = "(t-" + micros(origin, false) + ")";
    const std::string kx = keyedExpression(clip, KeyParam::PosX, since, double(timeline.width) / kPlacementUnity);
    const std::string ky = keyedExpression(clip, KeyParam::PosY, since, double(timeline.height) / kPlacementUnity);
    o << "overlay=x=";
    if (kx.empty()) o << "(W-w)/2" << (dx < 0 ? "" : "+") << dx;
    else o << "'(W-w)/2+(" << commas(kx) << ")'";
    o << ":y=";
    if (ky.empty()) o << "(H-h)/2" << (dy < 0 ? "" : "+") << dy;
    else o << "'(H-h)/2+(" << commas(ky) << ")'";
    o << ":eof_action=pass:format=yuv420" << (kx.empty() && ky.empty() ? "" : ":eval=frame");
    return o.str();
  };
  const std::string canvas = "color=c=black@0:s=" + std::to_string(timeline.width) + 'x' +
                             std::to_string(timeline.height) + ":r=" + formatRate(rate) + ",format=yuva420p";
  for (const Track* track : overlays) {
    const std::vector<Clip>& clips = track->clips;
    const auto spans = [&](const Clip& c) { return frameAt(c.end()) > frameAt(c.start); };
    // Half a dissolve after clips[k], in frames, as on the base sequence.
    const auto half = [&](std::size_t k) {
      return std::max<std::int64_t>(1, track->transitionAfter(clips[k].id)->duration / 2 / frame);
    };
    for (std::size_t i = 0; i < clips.size();) {
      if (!spans(clips[i])) {
        ++i;
        continue;
      }
      // A run: clips joined by dissolves.
      std::size_t end = i + 1;
      while (end < clips.size() && track->transitionAfter(clips[end - 1].id) != nullptr && spans(clips[end])) ++end;
      if (end - i == 1) {
        const Clip& clip = clips[i];
        const std::int64_t a = frameAt(clip.start), b = frameAt(clip.end());
        Ticks lead = 0;
        const std::string in = std::to_string(addInput(clip, 0, 0, &lead));
        if (!track->flags.hidden) {
          const std::string o = "o" + std::to_string(layer), out = "ov" + std::to_string(layer);
          ++layer;
          graph << placed(in, clip, b - a, 0) << ",tpad=start=" << a << ":color=black@0,settb=AVTB[" << o << "];";
          graph << '[' << vcur << "][" << o << ']' << overlayAt(clip, a * frame) << '[' << out << "];";
          vcur = out;
        }
        if (ownSound(clip) && audible(*track)) {
          const std::string mk = "m" + std::to_string(mixed++);
          graph << sound(in, clip, lead, sampleAtFrame(b) - sampleAtFrame(a), 0) << ",adelay=delays="
                << sampleAtFrame(a) << "S:all=1[" << mk << "];";
        }
        i = end;
        continue;
      }
      // A dissolve on an upper track is a true A-to-B cross-dissolve laid
      // over what is beneath: each clip of the run is placed on a full,
      // transparent frame (its handles included, as on the base), the frames
      // are premultiplied so xfade's linear blend is A(1-t)+B(t) in colour
      // and coverage alike (straight alpha would dim wherever only one side
      // covers), and the folded run is laid over once. Fading each overlay
      // separately would let the base show through by t(1-t).
      std::string cur;
      std::int64_t length = 0;
      for (std::size_t j = i; j < end; ++j) {
        const Clip& clip = clips[j];
        const std::int64_t before = j > i ? half(j - 1) : 0, after = j + 1 < end ? half(j) : 0;
        const std::int64_t a = frameAt(clip.start) - before, b = frameAt(clip.end()) + after;
        Ticks lead = 0;
        const std::string in = std::to_string(addInput(clip, before * frame, after * frame, &lead));
        if (!track->flags.hidden) {
          const std::string n = std::to_string(layer++);
          graph << placed(in, clip, b - a, before * frame) << ",settb=AVTB[o" << n << "];" << canvas
                << ",trim=end_frame=" << (b - a) << ",settb=AVTB[c" << n << "];[c" << n << "][o" << n << ']'
                << overlayAt(clip, before * frame) << ",premultiply=inplace=1[l" << n << "];";
          if (cur.empty()) {
            cur = "l" + n;
            length = b - a;
          } else {
            const std::int64_t d = 2 * before;
            graph << '[' << cur << "][l" << n << "]xfade=transition=fade:duration=" << micros(d * frame, false)
                  << ":offset=" << micros((length - d) * frame, false) << "[x" << n << "];";
            cur = "x" + n;
            length += b - a - d;
          }
        }
        if (ownSound(clip) && audible(*track)) {
          // Its sound crossfades too: linear ramps over each dissolve, as
          // the base's acrossfade, mixed at the run's place.
          const std::int64_t s0 = sampleAtFrame(a);
          graph << sound(in, clip, lead, sampleAtFrame(b) - s0, sampleAtFrame(a + before) - s0);
          if (before > 0) graph << ",afade=t=in:ss=0:ns=" << (sampleAtFrame(a + 2 * before) - s0) << ":curve=tri";
          if (after > 0)
            graph << ",afade=t=out:ss=" << (sampleAtFrame(b - 2 * after) - s0)
                  << ":ns=" << (sampleAtFrame(b) - sampleAtFrame(b - 2 * after)) << ":curve=tri";
          graph << ",adelay=delays=" << s0 << "S:all=1[m" << mixed++ << "];";
        }
      }
      if (!cur.empty()) {
        const std::string n = std::to_string(layer++);
        graph << '[' << cur << "]unpremultiply=inplace=1,tpad=start=" << frameAt(clips[i].start)
              << ":color=black@0,settb=AVTB[o" << n << "];[" << vcur << "][o" << n
              << "]overlay=x=0:y=0:eof_action=pass:format=yuv420[ov" << n << "];";
        vcur = "ov" + n;
      }
      i = end;
    }
  }
  graph << '[' << vcur << "]format=yuv420p[vout];[" << acur << "]anull[amain]";

  for (const Track& track : timeline.tracks) {
    if (track.kind != TrackKind::Audio || !audible(track)) continue;
    for (const Clip& clip : track.clips) {
      Ticks lead = 0;
      const std::string in = std::to_string(addInput(clip, 0, 0, &lead));
      graph << ';' << sound(in, clip, lead, sampleAt(clip.duration()), 0) << ",adelay=delays=" << sampleAt(clip.start)
            << "S:all=1[m" << mixed++ << ']';
    }
  }
  if (mixed > 0) {
    graph << ";[amain]";
    for (int j = 0; j < mixed; ++j) graph << "[m" << j << ']';
    // duration=first: the sequence decides the length. normalize=0: a mixed
    // clip does not halve the volume of everything else.
    graph << "amix=inputs=" << (mixed + 1) << ":duration=first:dropout_transition=0:normalize=0[aout]";
  }

  const std::string mixLabel = mixed > 0 ? "[aout]" : "[amain]";
  const int fps = std::max(1, int(std::lround(double(rate.num) / rate.den)));
  switch (preset) {
    case TimelinePreset::AudioAac:
    case TimelinePreset::AudioWav:
      // The picture is planned (it is what fixes the length) and discarded.
      graph << ";[vout]nullsink";
      args.insert(args.end(), {"-filter_complex", graph.str(), "-map", mixLabel, "-vn"});
      if (preset == TimelinePreset::AudioAac)
        args.insert(args.end(), {"-c:a", "aac", "-b:a", "256k", "-movflags", "+faststart"});
      else
        args.insert(args.end(), {"-c:a", "pcm_s16le"});
      plan.video_frames = 0;
      break;
    case TimelinePreset::Gif: {
      graph << ";[vout]fps=15,scale=640:-2:flags=lanczos,split[g0][g1];[g0]palettegen=stats_mode=diff[gp];"
               "[g1][gp]paletteuse=dither=sierra2_4a[gif];"
            << mixLabel << "anullsink";
      args.insert(args.end(), {"-filter_complex", graph.str(), "-map", "[gif]", "-loop", "0", "-f", "gif"});
      plan.video_frames = mulDivRound(plan.duration, 15, kTicksPerSecond);
      break;
    }
    case TimelinePreset::ProRes:
      args.insert(args.end(), {"-filter_complex", graph.str(), "-map", "[vout]", "-map", mixLabel, "-c:v", "prores_ks",
                               "-profile:v", "3", "-vendor", "apl0", "-pix_fmt", "yuv422p10le", "-c:a", "pcm_s16le"});
      break;
    case TimelinePreset::YouTube1080:
    case TimelinePreset::YouTube2160: {
      // YouTube's upload recommendations: H.264 High, closed GOP of half
      // the frame rate, ~12 Mbps at 1080p and ~45 at 2160p (30 fps), AAC.
      const bool uhd = preset == TimelinePreset::YouTube2160;
      args.insert(args.end(), {"-filter_complex", graph.str(), "-map", "[vout]", "-map", mixLabel, "-c:v",
                               "h264_videotoolbox", "-allow_sw", "1", "-profile:v", "high", "-b:v",
                               uhd ? "45M" : "12M", "-maxrate", uhd ? "68M" : "18M", "-bufsize", uhd ? "90M" : "24M",
                               "-g", std::to_string(std::max(1, fps / 2)), "-pix_fmt", "yuv420p", "-c:a", "aac",
                               "-b:a", "384k", "-ar", "48000", "-movflags", "+faststart"});
      break;
    }
    default:
      args.insert(args.end(), {"-filter_complex", graph.str(), "-map", "[vout]", "-map", mixLabel});
      appendEncoderArguments(preset == TimelinePreset::Hevc  ? ExportFormat::Mp4Hevc
                             : preset == TimelinePreset::Vp9 ? ExportFormat::WebmVp9
                                                             : format,
                             args);
  }
  args.push_back(detail::pathArgument(output));
  return plan;
}

}  // namespace wam::editor
