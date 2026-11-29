#include "editor/export_plan.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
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
  Ticks at = 0;
  const SourceFacts* first = nullptr;
  for (const Clip& clip : main.clips) {
    if (clip.start != at) return "the video track has a gap";
    at = clip.end();
    const auto found = facts.find(clip.media);
    if (found == facts.end()) return "a source has not been probed";
    const SourceFacts& f = found->second;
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

}  // namespace

ExportPlan planExport(const Timeline& timeline, const FactsByMedia& facts, ExportFormat format,
                      const std::filesystem::path& ffmpeg, const std::filesystem::path& output,
                      const std::filesystem::path& concat_list_path) {
  ExportPlan plan;
  if (const std::string why = validate(timeline); !why.empty()) {
    plan.error = "The project is not valid: " + why + '.';
    return plan;
  }
  if (format == ExportFormat::Gif) {
    plan.error = "GIF export is not available for timelines.";
    return plan;
  }
  plan.duration = timeline.duration();
  if (plan.duration <= 0) {
    plan.error = "The timeline is empty.";
    return plan;
  }
  const Track* main = nullptr;
  for (const Track& track : timeline.tracks) {
    if (track.kind != TrackKind::Video || track.clips.empty()) continue;
    if (main != nullptr) {
      plan.error = "Only one video track can be exported; compositing several is not supported yet.";
      return plan;
    }
    main = &track;
  }
  static const Track kNoVideo{TrackKind::Video, {}};
  if (main == nullptr) main = &kNoVideo;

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
  const std::string conform = "scale=" + size + ":force_original_aspect_ratio=decrease,pad=" + size +
                              ":(ow-iw)/2:(oh-ih)/2,setsar=1,format=yuv420p";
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
  // One seeked input per clip. The seek lands a quarter frame early (rounded
  // down), so the frame AT the in point survives FFmpeg's accurate seek even
  // when the source's timestamps are rounded (Matroska's milliseconds); the
  // audio then drops exactly that lead.
  const auto addInput = [&](const Clip& clip, Ticks* lead) {
    const Media& media = *timeline.findMedia(clip.media);
    const Ticks seek = std::max<Ticks>(0, clip.in - frame / 4);
    const Ticks seek_us = static_cast<Ticks>(Wide{seek} * 1'000'000 / kTicksPerSecond);
    const Ticks seek_floor = static_cast<Ticks>(Wide{seek_us} * kTicksPerSecond / 1'000'000);
    *lead = clip.in - seek_floor;
    if (seek_floor > 0) args.insert(args.end(), {"-ss", micros(seek_floor, false)});
    args.insert(args.end(), {"-t", micros(*lead + clip.duration() + kTicksPerSecond, true), "-i",
                             detail::pathArgument(media.path)});
    return inputs++;
  };

  int segments = 0;
  std::int64_t frames_done = 0;
  const auto addSegment = [&](const Clip* clip, std::int64_t end_frame) {
    const std::int64_t count = end_frame - frames_done;
    const std::int64_t samples = sampleAtFrame(end_frame) - sampleAtFrame(frames_done);
    frames_done = end_frame;
    if (count <= 0) return;
    const std::string n = std::to_string(count);
    const std::string m = std::to_string(samples);
    const std::string k = std::to_string(segments++);
    const std::string silence = "anullsrc=r=" + std::to_string(kExportSampleRate) + ":cl=stereo,atrim=end_sample=" + m;
    if (clip == nullptr) {
      graph << "color=c=black:s=" << timeline.width << 'x' << timeline.height << ":r=" << formatRate(rate)
            << ",trim=end_frame=" << n << ',' << conform << "[v" << k << "];" << silence << "[a" << k << "];";
      return;
    }
    Ticks lead = 0;
    const std::string in = std::to_string(addInput(*clip, &lead));
    // tpad/apad then trim: exactly N frames and M samples even if the source
    // runs a frame short at its end.
    graph << '[' << in << ":v:0]setpts=PTS-STARTPTS,fps=" << formatRate(rate)
          << ",tpad=stop_mode=clone:stop=-1,trim=end_frame=" << n << ",setpts=PTS-STARTPTS," << conform << "[v" << k
          << "];";
    if (timeline.findMedia(clip->media)->has_audio)
      graph << '[' << in << ":a:0]atrim=start=" << micros(lead, false) << ",asetpts=PTS-STARTPTS," << audio_format
            << ",apad,atrim=end_sample=" << m << ",asetpts=PTS-STARTPTS[a" << k << "];";
    else
      graph << silence << "[a" << k << "];";
  };

  for (const Clip& clip : main->clips) {
    addSegment(nullptr, frameAt(clip.start));  // the gap before it, if any
    addSegment(&clip, frameAt(clip.end()));
  }
  addSegment(nullptr, frameAt(plan.duration));  // the tail, if audio runs longer
  plan.video_frames = frames_done;
  plan.duration = frames_done * frame;
  if (segments == 0) {
    plan.error = "The timeline is shorter than one frame.";
    return plan;
  }

  for (int k = 0; k < segments; ++k) graph << "[v" << k << "][a" << k << ']';
  graph << "concat=n=" << segments << ":v=1:a=1[vout][amain]";

  int mixed = 0;
  for (const Track& track : timeline.tracks) {
    if (track.kind != TrackKind::Audio) continue;
    for (const Clip& clip : track.clips) {
      Ticks lead = 0;
      const std::string in = std::to_string(addInput(clip, &lead));
      graph << ";[" << in << ":a:0]atrim=start=" << micros(lead, false) << ",asetpts=PTS-STARTPTS," << audio_format
            << ",apad,atrim=end_sample=" << sampleAt(clip.duration()) << ",adelay=delays=" << sampleAt(clip.start)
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

  args.insert(args.end(), {"-filter_complex", graph.str(), "-map", "[vout]", "-map", mixed > 0 ? "[aout]" : "[amain]"});
  appendEncoderArguments(format, args);
  args.push_back(detail::pathArgument(output));
  return plan;
}

}  // namespace wam::editor
