// The timeline export planner. With no arguments: pure checks of the plans it
// produces. With `--e2e <fixture-ffmpeg> <ffmpeg> <ffprobe> <dir>`: synthesizes three sources
// into <dir>, probes them through the planner's own probe parsers, exports a
// 3-clip timeline both ways (re-encode with a gap and a mixed audio clip, and
// concat stream copy) and verifies the results' duration and exact frame
// count with ffprobe.
#include "editor/export_plan.hpp"

#include "support/expect.hpp"
#include "support/property.hpp"

#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

using namespace wam::editor;
namespace fs = std::filesystem;

namespace {

constexpr Ticks kSecond = kTicksPerSecond;

bool contains(const std::vector<std::string>& args, const std::string& value) {
  return std::find(args.begin(), args.end(), value) != args.end();
}

std::string graphOf(const ExportPlan& plan) {
  const auto& a = plan.command.arguments;
  const auto it = std::find(a.begin(), a.end(), "-filter_complex");
  return it == a.end() || it + 1 == a.end() ? std::string() : *(it + 1);
}

SourceFacts copyable(Ticks duration) {
  SourceFacts f;
  f.duration = duration;
  f.has_video = f.has_audio = true;
  f.width = 320;
  f.height = 180;
  f.video_rate = {30, 1};
  f.video_signature = "h264|High|320x180|yuv420p|1:1|30/1|1/15360";
  f.audio_signature = "aac|LC|48000|2|stereo|1/48000";
  f.b_frames = false;
  f.zero_start = true;
  for (Ticks t = 0; t < duration; t += kSecond) f.keyframes.push_back(t);
  return f;
}

struct Fixture {
  Project project;
  FactsByMedia facts;
  std::uint32_t a = 0, b = 0, silent = 0;
  Fixture() {
    a = *project.addMedia(mediaFromFacts("/m/it's a.mp4", copyable(4 * kSecond)));
    b = *project.addMedia(mediaFromFacts("/m/b.mp4", copyable(4 * kSecond)));
    SourceFacts other = copyable(4 * kSecond);
    other.has_audio = false;
    other.audio_signature.clear();
    other.video_signature = "h264|High|640x360|yuv420p|1:1|30/1|1/15360";
    silent = *project.addMedia(mediaFromFacts("/m/silent.mp4", other));
    facts[a] = copyable(4 * kSecond);
    facts[b] = copyable(4 * kSecond);
    facts[silent] = other;
  }
  ExportPlan plan(wam::ExportFormat format) const {
    return planExport(project.timeline(), facts, format, "/bin/ffmpeg", "/out/x.mkv", "/out/list.ffconcat");
  }
};

// The atempo chain planned for an audio clip at `speed`.
std::string tempoChainFor(std::int32_t speed) {
  Fixture f;
  const auto c = f.project.appendClip(1, f.a, 0, kSecond);
  if (!c || !f.project.setClipSpeed(*c, speed)) return {};
  return graphOf(f.plan(wam::ExportFormat::Mp4H264));
}

void pure() {
  {
    Fixture f;
    EXPECT(!f.plan(wam::ExportFormat::Mp4H264).error.empty());  // empty timeline
    f.project.appendClip(0, f.a, kSecond, 3 * kSecond);
    f.project.appendClip(0, f.b, 0, 2 * kSecond);
    f.project.appendClip(0, f.a, 3 * kSecond, 4 * kSecond);
    const ExportPlan copy = f.plan(wam::ExportFormat::MkvCopy);
    REQUIRE_DETAIL(copy.error.empty() && copy.stream_copy, copy.error + copy.copy_refusal);
    EXPECT(copy.concat_list ==
           "ffconcat version 1.0\n"
           "file '/m/it'\\''s a.mp4'\ninpoint 1.000000\noutpoint 3.000000\n"
           "file '/m/b.mp4'\noutpoint 2.000000\n"
           "file '/m/it'\\''s a.mp4'\ninpoint 3.000000\n");
    EXPECT(contains(copy.command.arguments, "/out/list.ffconcat") && contains(copy.command.arguments, "copy"));
    EXPECT(copy.command.arguments.back() == "/out/x.mkv");

    // The same timeline as H.264 is a re-encode with three segments.
    const ExportPlan encode = f.plan(wam::ExportFormat::Mp4H264);
    REQUIRE(encode.error.empty() && !encode.stream_copy);
    EXPECT(encode.video_frames == 150 && encode.duration == 5 * kSecond);
    EXPECT(graphOf(encode).find("concat=n=3:v=1:a=1") != std::string::npos);
    EXPECT(contains(encode.command.arguments, "h264_videotoolbox") || contains(encode.command.arguments, "libx264"));
    EXPECT(contains(encode.command.arguments, "/m/it's a.mp4"));  // a path is one argument, unquoted

    // Each refusal names itself and falls back to a re-encode.
    const auto refusedBy = [](Fixture& g) { return g.plan(wam::ExportFormat::MkvCopy); };
    {
      Fixture g = f;
      g.facts[g.b].video_signature += "x";
      const ExportPlan p = refusedBy(g);
      EXPECT(!p.stream_copy && p.copy_refusal.find("parameters") != std::string::npos && p.error.empty());
    }
    {
      Fixture g = f;
      g.facts[g.a].b_frames = true;
      EXPECT(refusedBy(g).copy_refusal.find("B-frames") != std::string::npos);
    }
    {
      Fixture g = f;
      g.project.trimStart(g.project.timeline().tracks[0].clips[0].id, kSecond / 30);
      EXPECT(refusedBy(g).copy_refusal.find("gap") != std::string::npos);
    }
    {
      Fixture g = f;
      g.project.appendClip(1, g.a, 0, kSecond);
      const ExportPlan p = refusedBy(g);
      EXPECT(p.copy_refusal.find("more than one track") != std::string::npos);
      EXPECT(graphOf(p).find("adelay=delays=0S:all=1") != std::string::npos);
      EXPECT(graphOf(p).find("amix=inputs=2") != std::string::npos);
    }
    {
      Fixture g = f;
      g.project.rippleDelete(g.project.timeline().tracks[0].clips[2].id);
      g.project.appendClip(0, g.a, kSecond / 2, kSecond);
      EXPECT(refusedBy(g).copy_refusal.find("start on a keyframe") != std::string::npos);
    }
    {
      Fixture g = f;
      g.facts.erase(g.b);
      EXPECT(refusedBy(g).copy_refusal.find("probed") != std::string::npos);
    }
    EXPECT(!f.plan(wam::ExportFormat::Gif).error.empty());
  }
  {
    // A gap, a video-only clip and a tail: black and silence fill them, and
    // the frame count follows the timeline exactly.
    Fixture f;
    f.project.insertClip(0, f.silent, 0, kSecond, kSecond / 2);
    f.project.appendClip(1, f.a, 0, 3 * kSecond);
    const ExportPlan p = f.plan(wam::ExportFormat::Mp4H264);
    REQUIRE(p.error.empty());
    EXPECT(p.video_frames == 90);
    const std::string g = graphOf(p);
    EXPECT(g.find("color=c=black:s=1920x1080:r=30/1,trim=end_frame=15") != std::string::npos);
    EXPECT(g.find("trim=end_frame=30") != std::string::npos);
    EXPECT(g.find("anullsrc=r=48000:cl=stereo,atrim=end_sample=24000") != std::string::npos);
    EXPECT(g.find("concat=n=3") != std::string::npos);  // gap, clip, tail
  }
  {
    // A dissolve folds two clips with xfade/acrossfade; an upper video
    // track is overlaid; neither changes the frame count.
    Fixture f;
    f.project.appendClip(0, f.a, kSecond, 3 * kSecond);
    const auto second = f.project.appendClip(0, f.b, kSecond, 3 * kSecond);
    f.project.appendClip(0, f.a, kSecond, 2 * kSecond);
    REQUIRE(f.project.addTransition(f.project.timeline().tracks[0].clips[0].id, kSecond));
    REQUIRE(second.has_value());
    const auto upper = f.project.addTrack(TrackKind::Video);
    REQUIRE(upper == 1u);
    f.project.insertClip(1, f.silent, 0, kSecond, 2 * kSecond);
    const ExportPlan p = f.plan(wam::ExportFormat::Mp4H264);
    REQUIRE_DETAIL(p.error.empty(), p.error);
    EXPECT(p.video_frames == 150);
    const std::string g = graphOf(p);
    EXPECT(g.find("xfade=transition=fade:duration=1.000000:offset=1.500000") != std::string::npos);
    EXPECT(g.find("acrossfade=ns=48000") != std::string::npos);
    EXPECT(g.find("tpad=start=60:color=black@0") != std::string::npos);
    EXPECT(g.find("overlay=x=(W-w)/2+0:y=(H-h)/2+0:eof_action=pass") != std::string::npos);
    EXPECT(f.plan(wam::ExportFormat::MkvCopy).copy_refusal.find("more than one track") != std::string::npos);
  }
  {
    // A dissolve on V2 is one cross-dissolve laid over V1: each clip placed
    // on a full transparent frame with its handle, premultiplied, xfaded,
    // and the run overlaid once at its start. Its sound crossfades.
    Fixture f;
    f.project.appendClip(0, f.a, 0, 4 * kSecond);
    const auto v2 = f.project.addTrack(TrackKind::Video);
    REQUIRE(v2 == 1u);
    f.project.insertClip(1, f.a, kSecond, 3 * kSecond, kSecond / 2);  // 0.5-2.5 s
    const auto x = f.project.timeline().tracks[1].clips[0].id;
    const auto y = f.project.appendClip(1, f.b, kSecond, 2 * kSecond);  // 2.5-3.5 s
    REQUIRE(y && f.project.setClipPlacement(*y, 2500, 0, 5000, 5000));
    REQUIRE(f.project.addTransition(x, 20 * kSecond / 30));  // 2.1666-2.8333 s
    const ExportPlan p = f.plan(wam::ExportFormat::Mp4H264);
    REQUIRE_DETAIL(p.error.empty(), p.error);
    EXPECT(p.video_frames == 120);
    const std::string g = graphOf(p);
    const auto at = [&g](const std::string& what) { return g.find(what); };
    // 60 + 10 frames out, 10 + 30 in; the fold is 60 + 10 + 30 = 100.
    EXPECT(at("color=c=black@0:s=1920x1080:r=30/1,format=yuva420p,trim=end_frame=70,") != std::string::npos);
    EXPECT(at("color=c=black@0:s=1920x1080:r=30/1,format=yuva420p,trim=end_frame=40,") != std::string::npos);
    EXPECT(at("overlay=x=(W-w)/2+480:y=(H-h)/2+0:eof_action=pass:format=yuv420,premultiply=inplace=1") !=
           std::string::npos);
    EXPECT(at("xfade=transition=fade:duration=0.666666:offset=1.666666") != std::string::npos);
    EXPECT(at("unpremultiply=inplace=1,tpad=start=15:color=black@0") != std::string::npos);
    EXPECT(at("overlay=x=0:y=0:eof_action=pass:format=yuv420") != std::string::npos);
    EXPECT(at("premultiply") < at("xfade") && at("xfade") < at("unpremultiply"));
    // Sound: out ramp over the last 20 frames of 70, in ramp over the first
    // 20 of 40, each delayed to where its clip's frames begin.
    EXPECT(at("afade=t=out:ss=80000:ns=32000:curve=tri,adelay=delays=24000S") != std::string::npos);
    EXPECT(at("afade=t=in:ss=0:ns=32000:curve=tri,adelay=delays=104000S") != std::string::npos);
    // A hidden V2 lays nothing over V1 but still sounds.
    TrackFlags hidden;
    hidden.hidden = true;
    REQUIRE(f.project.setTrackFlags(1, hidden));
    const std::string h = graphOf(f.plan(wam::ExportFormat::Mp4H264));
    EXPECT(h.find("xfade") == std::string::npos && h.find("overlay") == std::string::npos &&
           h.find("afade=t=in:ss=0:ns=32000") != std::string::npos);
  }
  {
    // Version 3: speed, sound, links, switches, placement, titles.
    Fixture f;
    const auto v = f.project.appendClip(0, f.a, 0, 2 * kSecond);
    const auto s = f.project.appendClip(1, f.a, 0, 2 * kSecond);
    REQUIRE(v && s && f.project.link(*v, *s));
    REQUIRE(f.project.setClipSpeed(*v, 32));  // half speed: 4 s, both
    REQUIRE(f.project.setClipSound(*s, -600, kSecond / 2, kSecond));
    ExportPlan p = f.plan(wam::ExportFormat::Mp4H264);
    REQUIRE_DETAIL(p.error.empty(), p.error);
    EXPECT(p.video_frames == 120);
    std::string g = graphOf(p);
    EXPECT(g.find("setpts=(PTS-STARTPTS)*64/32,fps=30/1") != std::string::npos);
    EXPECT(g.find("atempo=0.500000,") != std::string::npos);
    EXPECT(g.find("volume=-6.00dB,afade=t=in:ss=0:ns=24000:curve=tri,afade=t=out:ss=144000:ns=48000:curve=tri") !=
           std::string::npos);
    EXPECT(g.find("anullsrc=r=48000:cl=stereo,atrim=end_sample=192000[a0]") != std::string::npos);  // linked: V1 silent
    EXPECT(f.plan(wam::ExportFormat::MkvCopy).copy_refusal == "more than one track has clips");
    EXPECT(tempoChainFor(16).find("atempo=0.5,atempo=0.500000,") != std::string::npos);

    TrackFlags muted;
    muted.muted = true;
    REQUIRE(f.project.setTrackFlags(1, muted));
    g = graphOf(f.plan(wam::ExportFormat::Mp4H264));
    EXPECT(g.find("amix") == std::string::npos);  // the only sound is muted
    TrackFlags solo;
    solo.solo = true;
    REQUIRE(f.project.setTrackFlags(1, solo));
    EXPECT(graphOf(f.plan(wam::ExportFormat::Mp4H264)).find("amix=inputs=2") != std::string::npos);

    // Placement and a title on V2.
    const auto v2 = f.project.addTrack(TrackKind::Video);
    REQUIRE(v2);
    const auto pip = f.project.appendClip(*v2, f.b, 0, kSecond);
    REQUIRE(pip && f.project.setClipPlacement(*pip, 2500, -2500, 5000, 5000));
    Title words;
    words.text = "Hi";
    const auto title = f.project.addTitle(words, kSecond);
    REQUIRE(title);
    const auto card = f.project.appendClip(*v2, *title, 0, kSecond);
    REQUIRE(card && f.project.setClipSound(*card, 0, kSecond / 4, kSecond / 4));
    EXPECT(f.plan(wam::ExportFormat::Mp4H264).error == "A title has not been drawn.");
    f.facts[*title].image = "/cache/title.png";
    p = f.plan(wam::ExportFormat::Mp4H264);
    REQUIRE_DETAIL(p.error.empty(), p.error);
    g = graphOf(p);
    EXPECT(g.find("scale=960:540:force_original_aspect_ratio=decrease:force_divisible_by=2") != std::string::npos);
    EXPECT(g.find("colorchannelmixer=aa=0.5") != std::string::npos);
    EXPECT(g.find("overlay=x=(W-w)/2+480:y=(H-h)/2-270") != std::string::npos);
    EXPECT(g.find("fade=t=in:st=0.000000:d=0.250000:alpha=1,fade=t=out:st=0.750000:d=0.250000:alpha=1") != std::string::npos);
    const auto& args = p.command.arguments;
    // Effects: refused for copy, the stack in order, and a LUT required.
    ClipEffects fx;
    fx.crop_l = 1000;
    fx.flip_h = true;
    fx.rotation_cdeg = 9000;
    fx.saturation = 50;
    REQUIRE(f.project.setClipEffects(*v, fx));
    EXPECT(f.plan(wam::ExportFormat::Mp4H264).error == "A colour effect has not been prepared.");
    const ExportPlan withLut = planExport(f.project.timeline(), f.facts, wam::ExportFormat::Mp4H264, "/bin/ffmpeg",
                                          "/out/x.mkv", "/out/list.ffconcat", {{*v, "/cache/grade.cube"}});
    REQUIRE_DETAIL(withLut.error.empty(), withLut.error);
    const std::string fxg = graphOf(withLut);
    const auto at = [&fxg](const char* what) { return fxg.find(what); };
    EXPECT(at("crop=w=iw*(1-0.100000-0.000000)") < at(",hflip") && at(",hflip") < at(",rotate=a=1.570796") &&
           at(",rotate=") < at(",lut3d=file='/cache/grade.cube'"));
    EXPECT(planExport(f.project.timeline(), f.facts, wam::ExportFormat::Mp4H264, "/bin/ffmpeg", "/out/x.mkv",
                      "/out/l", {{*v, "/odd:path.cube"}}).error == "A colour effect has not been prepared.");
    const auto loop = std::find(args.begin(), args.end(), "-loop");
    EXPECT(loop != args.end() && loop + 1 != args.end() && *(loop + 1) == "1");
  }

  // Frame accounting: the output is exactly round(duration / frame) frames,
  // whatever the arrangement.
  wam::test::forAll("re-encode frame count follows the timeline", 0x7500, 200,
                    [](wam::test::Random& r, std::ostream& describe) {
    Fixture f;
    const Ticks frame = kSecond / 30;
    for (int i = 0, n = static_cast<int>(r.range(1, 6)); i < n; ++i) {
      const std::uint32_t m = r.chance(1, 2) ? f.a : f.silent;
      const Ticks in = r.range(0, 60) * frame;
      const Ticks out = std::min<Ticks>(4 * kSecond, in + r.range(1, 60) * frame);
      if (r.chance(1, 3)) f.project.appendClip(1, f.a, in, out);
      else f.project.insertClip(0, m, in, out, r.range(0, 200) * frame);
    }
    // Dissolves wherever they fit: still exactly the timeline's frames.
    const std::vector<Clip> base = f.project.timeline().tracks[0].clips;  // a copy: the edits replace it
    for (const Clip& c : base)
      if (r.chance(1, 2)) f.project.addTransition(c.id, r.range(2, 40) * frame);
    // And on V2, whose runs fold on their own.
    if (r.chance(1, 2)) {
      const std::size_t v2 = *f.project.addTrack(TrackKind::Video);
      for (int i = 0, n = static_cast<int>(r.range(1, 4)); i < n; ++i) {
        const Ticks in = r.range(0, 60) * frame;
        f.project.appendClip(v2, r.chance(1, 2) ? f.a : f.silent, in, std::min<Ticks>(4 * kSecond, in + r.range(1, 60) * frame));
      }
      const std::vector<Clip> upper = f.project.timeline().tracks[v2].clips;
      for (const Clip& c : upper)
        if (r.chance(2, 3)) f.project.addTransition(c.id, r.range(2, 40) * frame);
    }
    const ExportPlan p = f.plan(wam::ExportFormat::Mp4H264);
    const std::int64_t want = (f.project.timeline().duration() + frame / 2) / frame;
    describe << "frames " << p.video_frames << " want " << want << ' ' << p.error;
    return p.error.empty() && p.video_frames == want;
  });

  // Probe parsing, on ffprobe 9's actual shapes.
  const std::string flat =
      "streams.stream.0.index=0\nstreams.stream.0.codec_name=\"h264\"\nstreams.stream.0.profile=\"High\"\n"
      "streams.stream.0.codec_type=\"video\"\nstreams.stream.0.width=320\nstreams.stream.0.height=180\n"
      "streams.stream.0.pix_fmt=\"yuv420p\"\nstreams.stream.0.has_b_frames=0\n"
      "streams.stream.0.r_frame_rate=\"30/1\"\nstreams.stream.0.time_base=\"1/15360\"\n"
      "streams.stream.0.start_pts=0\nstreams.stream.0.duration_ts=61440\n"
      "streams.stream.0.disposition.attached_pic=0\n"
      "streams.stream.1.index=1\nstreams.stream.1.codec_name=\"aac\"\nstreams.stream.1.codec_type=\"audio\"\n"
      "streams.stream.1.sample_rate=\"48000\"\nstreams.stream.1.channels=2\nstreams.stream.1.start_pts=0\n"
      "streams.stream.1.time_base=\"1/48000\"\nstreams.stream.1.duration_ts=192000\n"
      "format.start_time=\"0.000000\"\nformat.duration=\"4.010000\"\n";
  const auto facts = parseStreamProbe(flat);
  REQUIRE(facts);
  EXPECT(facts->duration == 4 * kSecond && facts->has_video && facts->has_audio && !facts->b_frames &&
         facts->zero_start && facts->width == 320 && facts->video_rate == (FrameRate{30, 1}));
  SourceFacts keyed = *facts;
  EXPECT(parseKeyframeProbe("0,K__\n512,___\n15360,K__\nN/A,K__\n7,K__\n30720,K_\n", keyed) == 3);
  EXPECT((keyed.keyframes == std::vector<Ticks>{0, kSecond, 2 * kSecond}));  // pts 7 is not a whole tick
  EXPECT(!parseStreamProbe("format.duration=\"3\"\n"));
  std::string error;
  EXPECT(!parseStreamProbe("", &error) && !error.empty());
  EXPECT(decimalSecondsToTicks("1.5") == kSecond * 3 / 2 && decimalSecondsToTicks("0") == 0);
  EXPECT(!decimalSecondsToTicks("-1") && !decimalSecondsToTicks("1.") && !decimalSecondsToTicks("1e3") &&
         !decimalSecondsToTicks("N/A") && !decimalSecondsToTicks(""));
}

// ---- end to end --------------------------------------------------------

std::string slurp(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

bool run(const char* label, wam::ProcessCommand command) {
  wam::BackgroundJob job;
  if (!job.start(label, std::move(command))) return false;
  job.wait();
  if (!job.succeeded()) std::cerr << label << " exited " << job.exitCode() << '\n';
  return job.succeeded();
}

std::optional<SourceFacts> probe(const fs::path& ffprobe, const fs::path& input, const fs::path& dir) {
  auto stream = buildStreamProbe(ffprobe, input);
  stream.arguments.insert(stream.arguments.begin(), {"-o", (dir / "probe.txt").string()});
  auto keys = buildKeyframeProbe(ffprobe, input);
  keys.arguments.insert(keys.arguments.begin(), {"-o", (dir / "keys.txt").string()});
  if (!run("probe", std::move(stream)) || !run("keyframes", std::move(keys))) return std::nullopt;
  std::string error;
  auto facts = parseStreamProbe(slurp(dir / "probe.txt"), &error);
  if (!facts) {
    std::cerr << "probe parse: " << error << '\n';
    return std::nullopt;
  }
  parseKeyframeProbe(slurp(dir / "keys.txt"), *facts);
  return facts;
}

// Exact decoded frame count and container duration of `file`.
bool measure(const fs::path& ffprobe, const fs::path& file, const fs::path& dir, long* frames, double* seconds,
             bool* audio) {
  wam::ProcessCommand count{ffprobe,
                            {"-v", "error", "-o", (dir / "count.txt").string(), "-count_frames", "-show_entries",
                             "stream=codec_type,nb_read_frames:format=duration", "-of", "flat", file.string()}};
  if (!run("measure", std::move(count))) return false;
  const std::string text = slurp(dir / "count.txt");
  *audio = text.find("codec_type=\"audio\"") != std::string::npos;
  const auto frames_at = text.find("nb_read_frames=\"", text.find("codec_type=\"video\""));
  const auto duration_at = text.find("format.duration=\"");
  if (frames_at == std::string::npos || duration_at == std::string::npos) return false;
  *frames = std::stol(text.substr(frames_at + 16));
  *seconds = std::stod(text.substr(duration_at + 17));
  return true;
}

bool make2(const fs::path& ffmpeg, const fs::path& dir, const std::string& name, const std::string& video) {
  return run("fixture", wam::ProcessCommand{ffmpeg,
                                            {"-hide_banner", "-loglevel", "error", "-nostdin", "-y", "-f", "lavfi", "-i",
                                             video, "-f", "lavfi", "-i", "anullsrc=r=48000:cl=stereo", "-t", "4",
                                             "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-c:a",
                                             "aac", (dir / name).string()}});
}

int endToEnd(const fs::path& fixture_ffmpeg, const fs::path& ffmpeg, const fs::path& ffprobe,
             const fs::path& dir) {
  fs::remove_all(dir);
  fs::create_directories(dir);
  // Keyframe every second, no B-frames, so whole-second cuts can be copied.
  const auto make = [&](const std::string& name, const std::string& video, bool audio) {
    std::vector<std::string> args{"-hide_banner", "-loglevel", "error", "-nostdin", "-y", "-f", "lavfi", "-i", video};
    if (audio) args.insert(args.end(), {"-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000:duration=4"});
    args.insert(args.end(), {"-t", "4", "-c:v", "libx264", "-preset", "ultrafast", "-g", "30", "-keyint_min", "30",
                             "-sc_threshold", "0", "-bf", "0", "-pix_fmt", "yuv420p"});
    if (audio) args.insert(args.end(), {"-c:a", "aac", "-b:a", "96k"});
    args.push_back((dir / name).string());
    return run("fixture", wam::ProcessCommand{fixture_ffmpeg, args});
  };
  require(make("one.mp4", "testsrc2=size=320x180:rate=30", true) &&
              make("two.mp4", "testsrc=size=320x180:rate=30", true) &&
              make("three's.mp4", "smptebars=size=640x360:rate=30", false),
          "fixture generation");

  Project project;
  FactsByMedia facts;
  std::vector<std::uint32_t> ids;
  for (const char* name : {"one.mp4", "two.mp4", "three's.mp4"}) {
    const auto f = probe(ffprobe, dir / name, dir);
    require(f.has_value(), "probe");
    const auto id = project.addMedia(mediaFromFacts(fs::absolute(dir / name).string(), *f));
    require(id.has_value(), "addMedia");
    facts[*id] = *f;
    ids.push_back(*id);
  }
  expect(facts[ids[0]].keyframes.size() == 4, "one keyframe per second");
  expect(facts[ids[0]].duration == 4 * kSecond, "4 s fixture");

  const auto exportAndMeasure = [&](const char* name, wam::ExportFormat format, bool want_copy, long want_frames) {
    const fs::path output = dir / name;
    const fs::path list = dir / (std::string(name) + ".ffconcat");
    const ExportPlan plan = planExport(project.timeline(), facts, format, ffmpeg, output, list);
    require(plan.error.empty(), plan.error);
    expect(plan.stream_copy == want_copy, std::string(name) + ": copy decision (" + plan.copy_refusal + ")");
    if (plan.stream_copy) std::ofstream(list, std::ios::binary) << plan.concat_list;
    require(run(name, plan.command), std::string(name) + ": ffmpeg");
    long frames = 0;
    double seconds = 0;
    bool audio = false;
    require(measure(ffprobe, output, dir, &frames, &seconds, &audio), "measure");
    std::cout << name << ": " << frames << " frames, " << seconds << " s, audio " << audio << '\n';
    expect(frames == want_frames, std::string(name) + ": exact frame count");
    // A copy ends its audio on a whole AAC packet past the last cut (up to
    // ~21 ms per cut, three cuts here); a re-encode is cut by sample count.
    const double slack = plan.stream_copy ? 0.1 : 0.02;
    expect(std::abs(seconds - want_frames / 30.0) <= slack, std::string(name) + ": duration");
    expect(audio, std::string(name) + ": has audio");
  };

  // Copy: [one 1-3 s][two 0-2 s][one 3-4 s] = 5 s, 150 frames.
  project.appendClip(0, ids[0], kSecond, 3 * kSecond);
  project.appendClip(0, ids[1], 0, 2 * kSecond);
  project.appendClip(0, ids[0], 3 * kSecond, 4 * kSecond);
  exportAndMeasure("copy.mkv", wam::ExportFormat::MkvCopy, true, 150);

  // Re-encode: [one 0.5-2.5 s][three 1-2 s, other size, silent][gap 0.5 s]
  // [two 0-1.5 s], plus one's audio mixed in at 1 s = 5 s, 150 frames.
  const Ticks frame = kSecond / 30;
  Timeline cleared = project.timeline();
  for (Track& track : cleared.tracks) track.clips.clear();
  project.reset(cleared);
  project.appendClip(0, ids[0], 15 * frame, 75 * frame);
  project.appendClip(0, ids[2], kSecond, 2 * kSecond);
  project.insertClip(0, ids[1], 0, 45 * frame, 105 * frame);
  project.insertClip(1, ids[0], 0, kSecond, kSecond);
  expect(project.timeline().duration() == 5 * kSecond, "re-encode timeline is 5 s");
  exportAndMeasure("encoded.mp4", wam::ExportFormat::Mp4H264, false, 150);

  // A red-to-blue dissolve with a green picture-in-picture on V2: frame
  // count, and the colours the composite must have at three instants.
  require(make2(fixture_ffmpeg, dir, "red.mp4", "color=c=red:size=320x180:rate=30") &&
              make2(fixture_ffmpeg, dir, "blue.mp4", "color=c=blue:size=320x180:rate=30") &&
              make2(fixture_ffmpeg, dir, "green.mp4", "color=c=green:size=160x180:rate=30"),
          "colour fixtures");
  Project mixed;
  {
    Timeline t = mixed.timeline();
    t.width = 320;
    t.height = 180;
    mixed.reset(t);
  }
  FactsByMedia colour_facts;
  std::vector<std::uint32_t> colour;
  for (const char* name : {"red.mp4", "blue.mp4", "green.mp4"}) {
    const auto f = probe(ffprobe, dir / name, dir);
    require(f.has_value(), "probe colour");
    const auto id = mixed.addMedia(mediaFromFacts(fs::absolute(dir / name).string(), *f));
    colour_facts[*id] = *f;
    colour.push_back(*id);
  }
  const auto r = mixed.appendClip(0, colour[0], kSecond, 3 * kSecond);  // 0-2 s, handles both sides
  mixed.appendClip(0, colour[1], kSecond, 3 * kSecond);                  // 2-4 s
  // A third clip makes the incoming side of the dissolve a concatenated run
  // (whose time base differs from a single clip's: xfade needs them equal).
  mixed.appendClip(0, colour[0], 0, kSecond);                            // 4-5 s
  require(r && mixed.addTransition(*r, kSecond), "dissolve");             // 1.5-2.5 s
  require(mixed.addTrack(TrackKind::Video) == 1u, "V2");
  mixed.insertClip(1, colour[2], 0, kSecond, 3 * kSecond);               // 3-4 s, left half
  const fs::path composite = dir / "composite.mp4";
  const ExportPlan plan = planExport(mixed.timeline(), colour_facts, wam::ExportFormat::Mp4H264, ffmpeg, composite, dir / "x");
  require(plan.error.empty(), plan.error);
  require(run("composite", plan.command), "composite export");
  long frames = 0;
  double seconds = 0;
  bool audio = false;
  require(measure(ffprobe, composite, dir, &frames, &seconds, &audio), "measure composite");
  std::cout << "composite.mp4: " << frames << " frames, " << seconds << " s\n";
  expect(frames == 150, "composite: exact frame count");
  fs::path composite_path = composite;
  const auto pixel = [&](double at, int x, int y) {
    const fs::path raw = dir / "pixel.rgb";
    run("pixel", wam::ProcessCommand{fixture_ffmpeg, {"-v", "error", "-y", "-ss", std::to_string(at), "-i",
                                                       composite_path.string(), "-frames:v", "1", "-vf",
                                                       "crop=2:2:" + std::to_string(x) + ':' + std::to_string(y),
                                                       "-f", "rawvideo", "-pix_fmt", "rgb24", raw.string()}});
    const std::string bytes = slurp(raw);
    return bytes.size() >= 3 ? std::array<int, 3>{(unsigned char)bytes[0], (unsigned char)bytes[1], (unsigned char)bytes[2]}
                             : std::array<int, 3>{-1, -1, -1};
  };
  const auto near = [](std::array<int, 3> c, int r, int g, int b) {
    return std::abs(c[0] - r) < 45 && std::abs(c[1] - g) < 45 && std::abs(c[2] - b) < 45;
  };
  const auto red = pixel(1.0, 160, 90), mid = pixel(2.0, 160, 90), blue = pixel(2.8, 160, 90);
  const auto pip = pixel(3.5, 120, 90), beside = pixel(3.5, 20, 90);
  std::cout << "pixels: red " << red[0] << ',' << red[1] << ',' << red[2] << "  mid " << mid[0] << ',' << mid[1] << ','
            << mid[2] << "  blue " << blue[2] << "  pip " << pip[1] << "  beside " << beside[2] << '\n';
  expect(near(red, 255, 0, 0), "before the dissolve: red");
  expect(mid[0] > 70 && mid[0] < 190 && mid[2] > 70 && mid[2] < 190, "mid-dissolve: half red, half blue");
  expect(near(blue, 0, 0, 255), "after the dissolve: blue");
  expect(pip[1] > 90 && pip[0] < 60 && pip[2] < 60, "V2 overlay covers the centre");
  expect(near(beside, 0, 0, 255), "V2's transparent letterbox shows V1 beside it");

  // A dissolve on V2 over green on V1: red to blue, 1-2 s of a 3 s
  // timeline, (a) both full frame, (b) red full frame into a quarter-size
  // blue in the top-left, (c) both that quarter-size box. Mid-dissolve is
  // A/2 + B/2 where both cover, A/2 + green/2 where only A does (not the
  // dimmer A/4 + green/2 a straight-alpha blend gives), and green outside.
  require(make2(fixture_ffmpeg, dir, "green-full.mp4", "color=c=green:size=320x180:rate=30"), "green fixture");
  {
    Project p;
    {
      Timeline t = p.timeline();
      t.width = 320;
      t.height = 180;
      p.reset(t);
    }
    FactsByMedia f;
    std::vector<std::uint32_t> ids;
    for (const char* name : {"red.mp4", "blue.mp4", "green-full.mp4"}) {
      const auto probed = probe(ffprobe, dir / name, dir);
      require(probed.has_value(), "probe for the V2 dissolve");
      const auto id = p.addMedia(mediaFromFacts(fs::absolute(dir / name).string(), *probed));
      f[*id] = *probed;
      ids.push_back(*id);
    }
    p.appendClip(0, ids[2], 0, 3 * kSecond);
    require(p.addTrack(TrackKind::Video) == 1u, "V2 for the dissolve");
    const auto a = p.appendClip(1, ids[0], kSecond, 5 * kSecond / 2);  // 0-1.5 s
    const auto b = p.appendClip(1, ids[1], kSecond, 5 * kSecond / 2);  // 1.5-3 s
    require(a && b && p.addTransition(*a, kSecond), "V2 dissolve");     // 1-2 s
    const auto exportV2 = [&](const char* name, std::int32_t a_scale, std::int32_t b_scale) {
      Project q = p;
      // (A box: half size, centred a quarter frame up and left.)
      require((a_scale == kPlacementUnity || q.setClipPlacement(*a, -2500, -2500, a_scale, kPlacementUnity)) &&
                  (b_scale == kPlacementUnity || q.setClipPlacement(*b, -2500, -2500, b_scale, kPlacementUnity)),
              "V2 placement");
      const fs::path out = dir / name;
      const ExportPlan plan = planExport(q.timeline(), f, wam::ExportFormat::Mp4H264, ffmpeg, out, dir / "d");
      require(plan.error.empty(), plan.error);
      require(run(name, plan.command), std::string(name) + ": ffmpeg");
      long n = 0;
      double secs = 0;
      bool sound = false;
      require(measure(ffprobe, out, dir, &n, &secs, &sound), "measure V2 dissolve");
      expect(n == 90, std::string(name) + ": exact frame count");
      composite_path = out;
    };
    exportV2("v2-dissolve.mp4", kPlacementUnity, kPlacementUnity);
    const auto full = pixel(1.5, 160, 90), early = pixel(0.5, 160, 90), late = pixel(2.5, 160, 90);
    exportV2("v2-into-box.mp4", kPlacementUnity, 5000);
    const auto both = pixel(1.5, 80, 45), only = pixel(1.5, 240, 135);
    exportV2("v2-box.mp4", 5000, 5000);
    const auto boxed = pixel(1.5, 80, 45), outside = pixel(1.5, 240, 135);
    std::cout << "v2 dissolve: mid " << full[0] << ',' << full[1] << ',' << full[2] << "  into box: both " << both[0]
              << ',' << both[1] << ',' << both[2] << "  A only " << only[0] << ',' << only[1] << ',' << only[2]
              << "  box: in " << boxed[0] << ',' << boxed[1] << ',' << boxed[2] << "  outside " << outside[0] << ','
              << outside[1] << ',' << outside[2] << '\n';
    const auto half = [](std::array<int, 3> c, int r, int g, int b) {
      return std::abs(c[0] - r) < 25 && std::abs(c[1] - g) < 25 && std::abs(c[2] - b) < 25;
    };
    expect(near(early, 255, 0, 0) && near(late, 0, 0, 255), "V2 dissolve: red before, blue after");
    expect(half(full, 128, 0, 128), "V2 mid-dissolve: half red, half blue, no green");
    expect(half(both, 128, 0, 128), "V2 into a box: half red, half blue inside it");
    expect(half(only, 128, 64, 0), "V2 into a box: half red over half green outside it");
    expect(half(boxed, 128, 0, 128), "V2 boxed pair: half red, half blue in the box");
    expect(near(outside, 0, 128, 0) && outside[1] > 110, "V2 boxed pair: V1 untouched outside the box");
  }

  // Version 3 on real pixels: [red at double speed, 2 s of source -> 1 s]
  // [blue 1 s]; on V2 green at half scale in the top-left quadrant at half
  // opacity over 0-1 s, then a title (a yellow box on transparency) over
  // 1-2 s. 60 frames.
  require(run("title png", wam::ProcessCommand{fixture_ffmpeg, {"-v", "error", "-y", "-f", "lavfi", "-i",
                                                                 "color=c=yellow:s=320x180,format=rgba,geq=r=255:g=255:b=0:a='255*lt(X,80)*lt(Y,40)'",
                                                                 "-frames:v", "1", (dir / "title.png").string()}}),
          "title fixture");
  Project three;
  {
    Timeline t = three.timeline();
    t.width = 320;
    t.height = 180;
    three.reset(t);
  }
  FactsByMedia three_facts;
  std::vector<std::uint32_t> c3;
  for (const char* name : {"red.mp4", "blue.mp4", "green.mp4"}) {
    const auto f = probe(ffprobe, dir / name, dir);
    const auto id = three.addMedia(mediaFromFacts(fs::absolute(dir / name).string(), *f));
    three_facts[*id] = *f;
    c3.push_back(*id);
  }
  const auto fast = three.appendClip(0, c3[0], 0, 2 * kSecond);
  require(fast && three.setClipSpeed(*fast, 128), "double speed");
  three.appendClip(0, c3[1], 0, kSecond);
  require(three.addTrack(TrackKind::Video) == 1u, "V2 again");
  const auto pip3 = three.appendClip(1, c3[2], 0, kSecond);
  require(pip3 && three.setClipPlacement(*pip3, -2500, -2500, 5000, 5000), "placement");
  Title look;
  look.text = "box";
  const auto title = three.addTitle(look, kSecond);
  require(title && three.appendClip(1, *title, 0, kSecond), "title clip");
  three_facts[*title].image = fs::absolute(dir / "title.png");
  const fs::path v3 = dir / "v3.mp4";
  const ExportPlan plan3 = planExport(three.timeline(), three_facts, wam::ExportFormat::Mp4H264, ffmpeg, v3, dir / "y");
  require(plan3.error.empty(), plan3.error);
  require(run("v3", plan3.command), "v3 export");
  require(measure(ffprobe, v3, dir, &frames, &seconds, &audio), "measure v3");
  std::cout << "v3.mp4: " << frames << " frames, " << seconds << " s\n";
  expect(frames == 60, "v3: double speed halves the clip");
  composite_path = v3;
  const auto blend = pixel(0.5, 80, 45), clear = pixel(0.5, 240, 135);
  const auto box = pixel(1.5, 20, 10), under = pixel(1.5, 200, 120);
  std::cout << "v3 pixels: blend " << blend[0] << ',' << blend[1] << ',' << blend[2] << "  box " << box[0] << ','
            << box[1] << ',' << box[2] << '\n';
  expect(blend[0] > 80 && blend[0] < 200 && blend[1] > 30 && blend[1] < 110, "half-opacity green over red");
  expect(near(clear, 255, 0, 0), "outside the scaled picture: red");
  expect(near(box, 255, 255, 0), "the title's pixels");
  expect(near(under, 0, 0, 255), "the title's transparency shows V1");

  // Version 4 effects on pixels: saturation 0 turns red into its Rec.709
  // grey (the Rust grade, through lut3d); on a red|blue split, a flip puts
  // blue on the left, and cropping 45 % from the left leaves a 176-wide
  // picture, letterboxed: black where red was.
  require(make2(fixture_ffmpeg, dir, "split.mp4", "color=c=red:size=160x180:rate=30[l];color=c=blue:size=160x180:rate=30[r];[l][r]hstack"),
          "split fixture");
  const auto effectsRun = [&](const char* name, const ClipEffects& fx, double at, int x, int y) {
    Project p;
    {
      Timeline t = p.timeline();
      t.width = 320;
      t.height = 180;
      p.reset(t);
    }
    FactsByMedia f;
    const char* source = std::string(name) == "grey" ? "red.mp4" : "split.mp4";
    const auto probed = probe(ffprobe, dir / source, dir);
    const auto id = p.addMedia(mediaFromFacts(fs::absolute(dir / source).string(), *probed));
    f[*id] = *probed;
    const auto clip = p.appendClip(0, *id, 0, kSecond);
    require(clip && p.setClipEffects(*clip, fx), std::string(name) + ": effects");
    LutsByClip luts;
    if (fx.colour()) {
      luts[*clip] = fs::absolute(dir / (std::string(name) + ".cube"));
      require(writeColourLut(fx, luts[*clip]), "lut");
    }
    const fs::path out = dir / (std::string(name) + ".mp4");
    const ExportPlan plan4 = planExport(p.timeline(), f, wam::ExportFormat::Mp4H264, ffmpeg, out, dir / "z", luts);
    require(plan4.error.empty(), plan4.error);
    require(run(name, plan4.command), std::string(name) + " export");
    composite_path = out;
    return pixel(at, x, y);
  };
  ClipEffects grey;
  grey.saturation = 0;
  ClipEffects flipped;
  flipped.flip_h = true;
  ClipEffects cropped;
  cropped.crop_l = 4500;
  const auto g = effectsRun("grey", grey, 0.5, 160, 90);
  const auto fl = effectsRun("flip", flipped, 0.5, 20, 90);
  const auto cr = effectsRun("crop", cropped, 0.5, 40, 90);
  std::cout << "effects: grey " << g[0] << ',' << g[1] << ',' << g[2] << "  flip-left " << fl[2] << "  crop-right "
            << cr[0] << '\n';
  expect(std::abs(g[0] - g[1]) < 12 && std::abs(g[1] - g[2]) < 12 && g[0] > 30 && g[0] < 80,
         "saturation 0: red becomes its luma grey (~54)");
  expect(near(fl, 0, 0, 255), "a horizontal flip puts the blue half on the left");
  expect(near(cr, 0, 0, 0), "the cropped picture is narrower: black where the red half was");

  // Keyframes on pixels (the Rust-generated expressions): blue on V2 over
  // red fades in 0 -> 1 over the first second, and a half-size copy slides
  // from left to right; gain keys reach the plan as a volume expression.
  {
    Project p;
    {
      Timeline t = p.timeline();
      t.width = 320;
      t.height = 180;
      p.reset(t);
    }
    FactsByMedia f;
    std::vector<std::uint32_t> ids;
    for (const char* name : {"red.mp4", "blue.mp4"}) {
      const auto probed = probe(ffprobe, dir / name, dir);
      const auto id = p.addMedia(mediaFromFacts(fs::absolute(dir / name).string(), *probed));
      f[*id] = *probed;
      ids.push_back(*id);
    }
    p.appendClip(0, ids[0], 0, 2 * kSecond);
    require(p.addTrack(TrackKind::Video) == 1u, "V2 for keys");
    const auto top = p.appendClip(1, ids[1], 0, 2 * kSecond);
    require(top && p.setKeyframe(*top, KeyParam::Opacity, {0, 0, false}) &&
                p.setKeyframe(*top, KeyParam::Opacity, {kSecond, kPlacementUnity, false}),
            "opacity keys");
    const fs::path out = dir / "keys.mp4";
    const ExportPlan kp = planExport(p.timeline(), f, wam::ExportFormat::Mp4H264, ffmpeg, out, dir / "k");
    require(kp.error.empty(), kp.error);
    require(run("keys", kp.command), "keyframe export");
    composite_path = out;
    const auto half = pixel(0.5, 160, 90), full = pixel(1.5, 160, 90);
    std::cout << "keys: 0.5 s " << half[0] << ',' << half[2] << "  1.5 s " << full[0] << ',' << full[2] << '\n';
    expect(half[0] > 80 && half[0] < 180 && half[2] > 80 && half[2] < 180, "keyed opacity half way at 0.5 s");
    expect(near(full, 0, 0, 255), "keyed opacity held at 1 after the last key");

    // Position: half size, x from -0.25 to +0.25 of the frame over 2 s.
    Project slide = p;
    require(slide.removeKeyframe(*top, KeyParam::Opacity, 0) && slide.removeKeyframe(*top, KeyParam::Opacity, kSecond) &&
                slide.setClipPlacement(*top, 0, 0, 5000, kPlacementUnity) &&
                slide.setKeyframe(*top, KeyParam::PosX, {0, -2500, false}) &&
                slide.setKeyframe(*top, KeyParam::PosX, {2 * kSecond, 2500, false}),
            "position keys");
    const fs::path out2 = dir / "slide.mp4";
    const ExportPlan sp = planExport(slide.timeline(), f, wam::ExportFormat::Mp4H264, ffmpeg, out2, dir / "s");
    require(sp.error.empty(), sp.error);
    require(run("slide", sp.command), "slide export");
    composite_path = out2;
    const auto early = pixel(0.1, 60, 90), late = pixel(1.9, 60, 90);
    std::cout << "slide: left at 0.1 s " << early[2] << ", at 1.9 s " << late[2] << '\n';
    expect(near(early, 0, 0, 255), "keyed position: on the left early");
    expect(near(late, 255, 0, 0), "keyed position: gone from the left late");

    Project loud = p;
    const auto sound = loud.appendClip(loud.timeline().tracks.size() - 1, ids[0], 0, kSecond);
    // (red.mp4 has silent audio: the plan is what is checked.)
    if (sound && loud.setKeyframe(*sound, KeyParam::Gain, {0, -6000, true}) &&
        loud.setKeyframe(*sound, KeyParam::Gain, {kSecond / 2, 0, false})) {
      const std::string g = graphOf(planExport(loud.timeline(), f, wam::ExportFormat::Mp4H264, ffmpeg, dir / "l.mp4", dir / "l"));
      expect(g.find("volume=eval=frame:volume='pow(10\\,(if(lte(t\\,0.000000)\\,-60.000000") != std::string::npos,
             "gain keys become a per-frame volume expression in dB");
    }
  }
  // Every timeline preset, for accuracy: a 2 s, 30 fps project of the red
  // fixture, exported and probed -- codec, frame size, exact frame count,
  // duration (and, for the sound-only presets, no picture at all).
  {
    Project p;
    {
      Timeline t = p.timeline();
      t.width = 320;
      t.height = 180;
      p.reset(t);
    }
    FactsByMedia f;
    const auto probed = probe(ffprobe, dir / "red.mp4", dir);
    const auto id = p.addMedia(mediaFromFacts(fs::absolute(dir / "red.mp4").string(), *probed));
    f[*id] = *probed;
    p.appendClip(0, *id, 0, 2 * kSecond);
    struct Want {
      TimelinePreset preset;
      const char* vcodec;  // empty: no picture
      int width, height;
      long frames;
      const char* acodec;
    };
    const Want wants[] = {
        {TimelinePreset::H264, "h264", 320, 180, 60, "aac"},
        {TimelinePreset::Hevc, "hevc", 320, 180, 60, "aac"},
        {TimelinePreset::Vp9, "vp9", 320, 180, 60, "opus"},
        {TimelinePreset::Copy, "h264", 320, 180, 60, "aac"},
        {TimelinePreset::YouTube1080, "h264", 1920, 1080, 60, "aac"},
        {TimelinePreset::YouTube2160, "h264", 3840, 2160, 60, "aac"},
        {TimelinePreset::ProRes, "prores", 320, 180, 60, "pcm_s16le"},
        {TimelinePreset::AudioAac, "", 0, 0, 0, "aac"},
        {TimelinePreset::AudioWav, "", 0, 0, 0, "pcm_s16le"},
        {TimelinePreset::Gif, "gif", 640, 360, 30, ""},
    };
    for (const Want& want : wants) {
      const std::string name = "preset" + std::to_string(int(want.preset)) + timelinePresetExtension(want.preset);
      const fs::path out = dir / name;
      fs::remove(out);
      const ExportPlan pp = planTimelineExport(p.timeline(), f, want.preset, ffmpeg, out, dir / (name + ".ffconcat"));
      require(pp.error.empty(), name + ": " + pp.error);
      if (pp.stream_copy) std::ofstream(dir / (name + ".ffconcat"), std::ios::binary) << pp.concat_list;
      if (!run(name.c_str(), pp.command)) {
        expect(false, name + ": ffmpeg");
        continue;
      }
      run("probe", wam::ProcessCommand{ffprobe, {"-v", "error", "-o", (dir / "preset.txt").string(), "-count_frames",
                                                 "-show_entries", "stream=codec_type,codec_name,width,height,nb_read_frames:format=duration",
                                                 "-of", "flat", out.string()}});
      const std::string text = slurp(dir / "preset.txt");
      const auto field = [&text](const std::string& type, const std::string& key) -> std::string {
        // flat output: streams.stream.N.<key>=...; find the stream of `type`.
        for (std::size_t at = text.find("codec_type=\"" + type + "\""); at != std::string::npos;) {
          const std::size_t head = text.rfind("streams.stream.", at);
          const std::string prefix = text.substr(head, text.find('.', head + 15) - head + 1);
          const std::size_t k = text.find(prefix + key + "=");
          if (k == std::string::npos) return {};
          std::string v = text.substr(k + prefix.size() + key.size() + 1);
          v = v.substr(0, v.find('\n'));
          if (!v.empty() && v.front() == '"') v = v.substr(1, v.size() - 2);
          return v;
        }
        return {};
      };
      const std::string vcodec = field("video", "codec_name"), acodec = field("audio", "codec_name");
      const auto duration_at = text.find("format.duration=\"");
      const double seconds = duration_at == std::string::npos ? -1 : std::stod(text.substr(duration_at + 17));
      std::cout << name << ": video " << vcodec << ' ' << field("video", "width") << 'x' << field("video", "height")
                << " frames " << field("video", "nb_read_frames") << ", audio " << acodec << ", " << seconds << " s\n";
      expect(vcodec == want.vcodec, name + ": video codec " + vcodec);
      expect(acodec == want.acodec, name + ": audio codec " + acodec);
      if (*want.vcodec != '\0') {
        expect(field("video", "width") == std::to_string(want.width) && field("video", "height") == std::to_string(want.height),
               name + ": frame size");
        expect(field("video", "nb_read_frames") == std::to_string(want.frames), name + ": exact frame count");
      }
      // Compressed sound ends on a whole packet (AAC 21 ms, Opus 20 ms); GIF
      // has no sound and frame-rounds to 1/15 s.
      expect(std::abs(seconds - 2.0) <= 0.05, name + ": duration " + std::to_string(seconds));
    }
    // GIF: refused past 30 s.
    Project longer = p;
    longer.appendClip(0, *id, 0, 4 * kSecond);
    for (int i = 0; i < 8; ++i) longer.appendClip(0, *id, 0, 4 * kSecond);
    expect(planTimelineExport(longer.timeline(), f, TimelinePreset::Gif, ffmpeg, dir / "long.gif", dir / "x").error.find("30 seconds") !=
               std::string::npos,
           "GIF longer than 30 s is refused");
  }
  return failures == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  // --plan <project.wamedit>: print the re-encode plan's arguments, one per
  // line (for diagnosing an export from a saved project).
  if (argc == 3 && std::string(argv[1]) == "--plan") {
    std::string error;
    const auto timeline = parse(slurp(argv[2]), &error);
    if (!timeline) {
      std::cerr << error << '\n';
      return 1;
    }
    const ExportPlan plan = planExport(*timeline, {}, wam::ExportFormat::Mp4H264, "ffmpeg", "out.mp4", "list");
    if (!plan.error.empty()) std::cerr << plan.error << '\n';
    for (const auto& argument : plan.command.arguments) std::cout << argument << '\n';
    return plan.error.empty() ? 0 : 1;
  }
  if (argc == 6 && std::string(argv[1]) == "--e2e") return endToEnd(argv[2], argv[3], argv[4], argv[5]);
  if (argc != 1) {
    std::cerr << "usage: wam_timeline_export_test [--e2e <fixture-ffmpeg> <ffmpeg> <ffprobe> <dir>]\n";
    return 2;
  }
  pure();
  if (failures == 0) std::cout << "timeline export: all checks passed\n";
  return failures == 0 ? 0 : 1;
}
