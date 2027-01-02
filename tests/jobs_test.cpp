#include "jobs.hpp"

#include <algorithm>
#include <iterator>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#ifndef _WIN32
#include <cerrno>
#include <csignal>
#include <unistd.h>

#endif

#include "support/expect.hpp"
#include "support/process_wait.hpp"

static_assert(noexcept(std::declval<wam::BackgroundJob&>().cancel()),
              "background cancellation must remain no-throw");

std::string readFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(input),
                     std::istreambuf_iterator<char>());
}

void writeFile(const std::filesystem::path& path, const std::string& contents) {
  std::ofstream output(path, std::ios::binary);
  output << contents;
}

// How long a test waits for what is about to happen. On a busy machine that can
// take many seconds; each wait ends as soon as it has. A child that has to be
// stopped would run for kUnstopped, so ending within kPatience shows that it was.
constexpr auto kPatience = std::chrono::seconds(60);
constexpr auto kUnstopped = std::chrono::seconds(300);

#ifndef _WIN32
void exitSuccessfullyOnTerm(int) { _exit(0); }
#endif

int main(int argc, char** argv) {
  if (argc == 4 && std::string(argv[1]) == "--structured-child") {
    writeFile(argv[2], argv[3]);
    // FFmpeg ends at once if it cannot report progress on stdout.
    return std::puts("progress") < 0 || std::fflush(stdout) != 0;
  }
  if ((argc == 2 || argc == 3) &&
      std::string(argv[1]) == "--structured-slow-child") {
    // Optional started marker: the test cancels only once the child runs.
    if (argc == 3) writeFile(argv[2], "started");
    std::this_thread::sleep_for(kUnstopped);
    return 0;
  }
  if (argc == 2 && std::string(argv[1]) == "--structured-fast-child")
    return 0;
#ifndef _WIN32
  if (argc == 3 &&
      std::string(argv[1]) == "--structured-descendant-leader") {
    signal(SIGTERM, exitSuccessfullyOnTerm);
    const pid_t descendant = fork();
    if (descendant < 0) return 3;
    if (descendant == 0) {
      signal(SIGTERM, SIG_IGN);
      writeFile(argv[2], std::to_string(getpid()));
      for (;;) pause();
    }
    for (;;) pause();
  }
#endif

  expect(wam::atempoFilter(1.0) == "atempo=1", "1x atempo");
  expect(wam::atempoFilter(4.0) == "atempo=2,atempo=2", "4x atempo chain");
  expect(wam::atempoFilter(0.25) == "atempo=0.5,atempo=0.5", "0.25x atempo chain");
  // asetrate has no variable for the stream's own sample rate, so every term
  // in the varispeed chain must be a literal number. A filter argument that
  // reads as an expression here is one FFmpeg refuses to parse at run time.
  expect(wam::varispeedFilter(2.0) ==
             "aresample=48000,asetrate=96000,aresample=48000",
         "2x varispeed chain");
  expect(wam::varispeedFilter(1.0) ==
             "aresample=48000,asetrate=48000,aresample=48000",
         "1x varispeed chain is a no-op");
  expect(wam::varispeedFilter(0.5) ==
             "aresample=48000,asetrate=24000,aresample=48000",
         "0.5x varispeed chain");
  expect(wam::varispeedFilter(2.0).find("sample_rate") == std::string::npos,
         "varispeed uses literal rates, not filter variables");
  wam::EditOptions options;
  options.input = "/tmp/a file.mov";
  options.output = "/tmp/out.mp4";
  options.in_seconds = 2.0;
  options.out_seconds = 8.0;
  options.speed = 2.0;
  const auto process = wam::buildExportProcess("ffmpeg", options);
  const auto seek = std::find(process.arguments.begin(), process.arguments.end(),
                              "-ss");
  const auto trim = std::find(process.arguments.begin(), process.arguments.end(),
                              "-t");
  const auto input = std::find(process.arguments.begin(), process.arguments.end(),
                               "-i");
  expect(seek != process.arguments.end(), "input seek is present");
  expect(trim != process.arguments.end(), "trim duration is present");
  expect(input != process.arguments.end() && trim < input,
         "trim duration is an input option before -i");
  // One line per packet up to In, which is time zero: the picture showing
  // there is the latest of them, whatever order they are stored in.
  expect(wam::parseExportSource(
             "Stream #0:0 -> #0:0 (copy)\n#tb 0: 1/1000\n"
             "0, -1500, -1500, 1, 90, 0x1\n0, -1400, -250, 1, 90, 0x2\n"
             "0, -1300, -900, 1, 90, 0x3\n0, 0, 40, 1, 90, 0x4\n")
                 .picture_lead == 0.25,
         "the picture showing at In is found");
  // Stored order, because that is what the copied file starts with.
  expect(wam::parseExportSource("#tb 0: 1/1000\n0, -1500, -1400, 1, 90, 0x1\n"
                                "0, -1400, -1500, 1, 90, 0x2\n").copy_lead == 1.5,
         "what a copy has before In is found");
  expect(wam::parseExportSource("Invalid data found").picture_lead == 0.0,
         "an unreadable source has no picture lead");

  // Which pictures stay on the GPU from the decoder to the encoder: those that
  // come out the same there, and no others.
  const auto described = [](const std::string& video, const std::string& more = {}) {
    return wam::parseExportSource("Input #0, mov, from 'a':\n  Stream #0:0[0x1](und): Video: " +
                                  video + ", 4283 kb/s, 30 fps (default)\n" + more +
                                  "Output #0, framecrc, to 'pipe:':\n"
                                  "  Stream #0:0(und): Video: h264, yuv420p(progressive), 9x9\n");
  };
  const std::string turned = "    Side data:\n      Display Matrix: rotation of -90.00 degrees\n";
  const auto wide = described("h264 (High) (avc1 / 0x31637661), yuv420p(tv, bt709, progressive), "
                              "720x576 [SAR 64:45 DAR 16:9]");
  expect(wide.gpu && wide.pixel_width == 64 && wide.pixel_height == 45,
         "8-bit H.264 stays on the GPU, and the shape of its pixels is known");
  expect(described("hevc (Main), yuv420p, 1920x1080").gpu &&
             described("vp9 (Profile 0), yuv420p(tv, progressive), 1280x720, SAR 1:1 DAR 16:9").gpu &&
             // The release's FFmpeg has no other decoder for it.
             described("av1 (Main) (av01 / 0x1), yuv420p(tv, progressive), 9x9").gpu,
         "so do HEVC, VP9 and AV1");
  expect(described("av1 (Main), yuv420p, 9x9").gpu_only &&
             !described("av1 (libdav1d) (Main), yuv420p, 9x9").gpu_only && !wide.gpu_only,
         "AV1 has to, where FFmpeg has no decoder of its own for it");
  for (const char* other :
       {"hevc (Main 10) (hvc1 / 0x1), yuv420p10le(tv, bt709, progressive), 9x9",
        "hevc (Rext) (hvc1 / 0x1), yuv422p10le(tv, bt2020nc/bt2020/smpte2084, progressive), 9x9",
        "h264 (High 4:2:2), yuv422p(tv, progressive), 9x9", "h264 (High), yuvj420p(pc, progressive), 9x9",
        "vp9 (Profile 0), yuv420p(pc, progressive), 9x9", "h264 (High), yuv420p(tv, top first), 9x9",
        "h264 (High), yuv420p(bottom coded first (swapped)), 9x9",
        "prores (HQ) (apch / 0x1), yuv422p10le(tv, progressive), 9x9", "mpeg4, yuv420p, 9x9"})
    expect(!described(other).gpu, std::string("not on the GPU: ") + other);
  const auto hdr = described("hevc (Main 10) (hvc1 / 0x1), yuv420p10le(tv, bt2020nc/bt2020/arib-std-b67, "
                             "progressive), 9x9",
                             "    Side data:\n      DOVI configuration record: version: 1.0, profile: 8, "
                             "level: 4, rpu flag: 1, el flag: 0, bl flag: 1, compatibility id: 4, compression: 0\n");
  expect(hdr.hdr && hdr.deep && hdr.gpu && !hdr.dolby_only, "HDR in 10 bits stays on the GPU");
  const auto old_export = described("hevc (Main), yuv420p(tv, bt2020nc/bt2020/smpte2084, progressive), 9x9");
  expect(old_export.hdr && !old_export.deep && old_export.gpu && !wide.hdr, "so does HDR in 8 bits");
  // Profile 5, and AV1's profile 10 with the number 0, have only Dolby's own
  // picture. The others have an ordinary one, whatever an old file says.
  for (const auto& [profile, number, only] : {std::tuple{5, 0, true}, {10, 0, true}, {10, 1, false}, {10, 4, false},
                                              {8, 1, false}, {8, 4, false}, {8, 0, false}, {7, 6, false}, {7, 0, false},
                                              {4, 0, false}, {9, 0, false}})
    expect(described("hevc (Main 10) (dvh1 / 0x1), yuv420p10le(pc), 9x9",
                     "    Side data:\n      DOVI configuration record: version: 1.0, profile: " + std::to_string(profile) +
                         ", level: 6, rpu flag: 1, el flag: 0, bl flag: 1, compatibility id: " + std::to_string(number) +
                         ", compression: 0\n").dolby_only == only,
           "Dolby Vision profile " + std::to_string(profile) + "." + std::to_string(number));
  // The channel that plays, not the file's first.
  const std::string two = "Input #0, mpegts, from 'a':\n  Program 1 \n  Stream #0:0[0x100]: Video: h264 (High), "
                          "yuv420p(progressive), 320x180 [SAR 1:1 DAR 16:9]\n  Program 2 \n  Stream #0:2[0x102]: Video: "
                          "hevc (Main 10), yuv420p10le(tv, bt2020nc/bt2020/smpte2084), 640x360 [SAR 4:3 DAR 16:9]\n";
  expect(!wam::parseExportSource(two, 1).hdr && wam::parseExportSource(two, 2).hdr &&
             wam::parseExportSource(two, 2).pixel_width == 4 && wam::parseExportSource(two, 1).pixel_width == 1,
         "each channel is described by its own picture");
  const auto phone = described("h264 (High), yuv420p(progressive), 9x9", turned);
  expect(phone.gpu && phone.turned && !wide.turned, "a turn the file asks for is noticed");
  expect(described("h264 (High), yuv420p(progressive), 9x9",
                   "    Side data:\n      Frame Cropping: 80/82/40/40\n").stored_crop ==
             "scale_vt=w=floor((iw-162)/2)*2:h=floor((ih-80)/2)*2,",
         "a crop the file asks for is taken there too");
  // The matrix of a track header, and what FFmpeg does for it in memory.
  const auto stored = [](int a, int b, int c, int d, char version = 0) {
    std::string header = std::string("moovtrak\0\0\0\\tkhd", 16) + version +
                         std::string(version ? 51 : 39, '\0');
    for (const int entry : {a, b, 0, c, d, 0, 0, 0, 1 << 14}) {
      const auto value = static_cast<std::uint32_t>(entry) * (1U << 16);
      for (const int shift : {24, 16, 8, 0}) header += static_cast<char>(value >> shift);
    }
    return wam::parseStoredTurn(header);
  };
  for (const wam::PictureTurn turn : {wam::PictureTurn{1, 0, 0, 1}, {-1, 0, 0, 1}, {1, 0, 0, -1},
                                      {-1, 0, 0, -1}, {0, 1, -1, 0}, {0, -1, 1, 0}, {0, 1, 1, 0},
                                      {0, -1, -1, 0}})
    for (const char version : {0, 1})
      expect(stored(turn.right_x, turn.right_y, turn.down_x, turn.down_y, version) == turn,
             "each of the eight ways a picture can be stored is read");
  expect(!stored(1, 1, -1, 1) && !stored(2, 0, 0, 1) && !wam::parseStoredTurn("tkhd") &&
             !wam::parseStoredTurn(""),
         "any other, and a header cut short, are not for the GPU");
  expect(!described("mjpeg, yuvj420p(pc), 300x300 (attached pic)",
                    "  Stream #0:1: Video: hevc (Main 10), yuv420p10le(tv), 9x9\n").gpu,
         "a cover is not the picture");
#ifdef __APPLE__
  expect(std::find(process.arguments.begin(), process.arguments.end(),
                   "h264_videotoolbox") != process.arguments.end(),
         "macOS defaults to VideoToolbox export");
#else
  expect(std::find(process.arguments.begin(), process.arguments.end(),
                   "libx264") != process.arguments.end(),
         "non-Apple platforms default to libx264 export");
#endif

  {
    // The shared poll helper must report a consuming predicate (true once)
    // as met, even when the deadline has already passed.
    bool pending = true;
    expect(waitUntil([&] { return std::exchange(pending, false); },
                     std::chrono::seconds(0)),
           "waitUntil reports a consuming predicate that held");
  }

  {
    // ------------------------------------------------------------------
    // Export presets. Pure argv assertions -- no encoder runs here; the
    // container/codec matrix is proved by running the real commands
    // separately. What this pins is the part that must never drift: which
    // container each preset selects, when a stream copy is legal, the crop
    // filter's exact shape, and that the DEFAULT preset's command is
    // unchanged by any of it.
    using wam::ExportFormat;

    const auto contains = [](const wam::ProcessCommand& command,
                             const std::string& value) {
      return std::find(command.arguments.begin(), command.arguments.end(),
                       value) != command.arguments.end();
    };

    expect(std::string(wam::exportFormatExtension(ExportFormat::Mp4H264)) ==
               ".mp4" &&
           std::string(wam::exportFormatExtension(ExportFormat::Mp4Hevc)) ==
               ".mp4" &&
           std::string(wam::exportFormatExtension(ExportFormat::WebmVp9)) ==
               ".webm" &&
           std::string(wam::exportFormatExtension(ExportFormat::MkvCopy)) ==
               ".mkv" &&
           std::string(wam::exportFormatExtension(ExportFormat::Gif)) == ".gif",
           "each preset names the container extension FFmpeg selects by");

    // The default preset, with no crop, in full. This is the regression that
    // matters most: most exports are this one.
    wam::EditOptions baseline;
    baseline.input = "/tmp/a file.mov";
    baseline.output = "/tmp/out.mp4";
    baseline.in_seconds = 2.0;
    baseline.out_seconds = 8.0;
    baseline.speed = 2.0;
    const std::vector<std::string> expected_default = {
        "-hide_banner", "-loglevel", "level+warning", "-nostdin", "-y",
        "-progress", "pipe:1", "-stats_period", "5",
        "-ss", "2", "-t", "6", "-i", "/tmp/a file.mov",
        "-map", "0:V:0?", "-map", "0:a:0?",
        "-filter:v",
        "trim=end=6,setpts=if(gte(T\\,6-0.0005)*gt("
        "(6-if(isnan(FR)\\,0.04\\,1/FR)*2)-PREV_INT\\,0.002)\\,"
        "(6-if(isnan(FR)\\,0.04\\,1/FR)*2)/TB\\,PTS),"
        "tpad=stop=1:stop_mode=clone,trim=end=6,setpts=PTS/2",
        "-filter:a", "aresample=async=1:first_pts=0,atrim=end=6,atempo=2,dcshift=shift=0.00001",
        "-t", "3", "-map_chapters", "-1",
#ifdef __APPLE__
        "-c:v", "h264_videotoolbox", "-allow_sw", "1",
        "-q:v", "65", "-g", "100000", "-force_key_frames",
        "expr:if(isnan(prev_forced_t),1,gte(t,prev_forced_t+1)*gte(n,prev_forced_n+12))",
        "-pix_fmt", "yuv420p",
#else
        "-c:v", "libx264", "-preset", "veryfast", "-crf", "18",
        "-pix_fmt", "yuv420p",
#endif
        "-c:a", "aac", "-b:a", "192k", "-movflags", "+faststart",
        "/tmp/out.mp4"};
    expect(wam::buildExportProcess("ffmpeg", baseline).arguments ==
               expected_default,
           "the default preset's argv is as written here, element for element");
    wam::EditOptions numbered = baseline;
    numbered.audio_stream = "i:4353";
    expect(contains(wam::buildExportProcess("ffmpeg", numbered), "0:i:4353"),
           "a re-encode takes the audio stream it is given, by FFmpeg's name, or fails");
    numbered.audio_stream = "p:2:a:0";
    expect(contains(wam::buildExportProcess("ffmpeg", numbered), "0:p:2:a:0?"),
           "the first one there is may be none");
    numbered.program = 2;
    expect(contains(wam::buildExportProcess("ffmpeg", numbered), "0:p:2:V:0?"),
           "and the picture of the program that plays");

#ifdef __APPLE__
    // Runnable regression guard: neither macOS preference may request x264.
    for (bool hardware : {false, true}) {
      baseline.prefer_hardware_encoder = hardware;
      const auto command = wam::buildExportProcess("ffmpeg", baseline);
      expect(command.arguments == expected_default && !contains(command, "libx264"),
             "both macOS H.264 preferences use VideoToolbox with allow_sw=1");
    }
#endif

    // Stream copy is legal only at 1x with no crop, and the predicate is the
    // one the UI asks too -- so the sheet can never promise a copy the
    // encoder declines.
    wam::EditOptions copy_options = baseline;
    copy_options.format = ExportFormat::MkvCopy;
    copy_options.speed = 1.0;
    copy_options.output = "/tmp/out.mkv";
    expect(wam::exportUsesStreamCopy(copy_options),
           "MKV at 1x with no crop is a stream copy");
    const auto copy_command = wam::buildExportProcess("ffmpeg", copy_options);
    expect(contains(copy_command, "copy") && !contains(copy_command, "-filter:v"),
           "a stream copy carries no filters, because it never decodes");

    wam::EditOptions retimed_copy = copy_options;
    retimed_copy.speed = 2.0;
    expect(!wam::exportUsesStreamCopy(retimed_copy),
           "a retime makes a stream copy illegal");
    wam::EditOptions cropped_copy = copy_options;
    cropped_copy.crop = wam::CropRect{0.1, 0.1, 0.5, 0.5};
    expect(!wam::exportUsesStreamCopy(cropped_copy),
           "a crop makes a stream copy illegal");
    expect(contains(wam::buildExportProcess("ffmpeg", cropped_copy),
                    "-filter:v"),
           "an MKV that cannot copy re-encodes instead of silently dropping "
           "the crop");

    // HEVC needs the hvc1 sample entry or Apple's own players refuse the file.
    wam::EditOptions hevc = baseline;
    hevc.format = ExportFormat::Mp4Hevc;
    const auto hevc_command = wam::buildExportProcess("ffmpeg", hevc);
    expect(contains(hevc_command, "hevc_videotoolbox") &&
               contains(hevc_command, "hvc1"),
           "HEVC exports are tagged hvc1, not FFmpeg's default hev1");
    // It halves the encoder's speed or worse, and FFmpeg's 12 pictures between
    // keyframes make the file larger.
    wam::EditOptions mkv = baseline;
    mkv.format = ExportFormat::MkvCopy;
    for (const auto& command : {process, hevc_command, wam::buildExportProcess("ffmpeg", mkv)})
      expect(!contains(command, "-realtime"), "no export is held to real time");
    expect(contains(hevc_command, "-force_key_frames"), "HEVC has a keyframe a second too");

    // VP9 needs -b:v 0 or the CRF is ignored and libvpx uses a very low
    // default bitrate instead.
    wam::EditOptions vp9 = baseline;
    vp9.format = ExportFormat::WebmVp9;
    const auto vp9_command = wam::buildExportProcess("ffmpeg", vp9);
    expect(contains(vp9_command, "libvpx-vp9") && contains(vp9_command, "-b:v") &&
               contains(vp9_command, "0") && contains(vp9_command, "libopus"),
           "WebM pairs VP9 in constant-quality mode with Opus");

    // GIF owns the whole filter graph (filter_complex and filter:v are
    // mutually exclusive) and carries no audio.
    wam::EditOptions gif = baseline;
    gif.format = ExportFormat::Gif;
    const auto gif_command = wam::buildExportProcess("ffmpeg", gif);
    expect(contains(gif_command, "-filter_complex") &&
               !contains(gif_command, "-filter:v") &&
               contains(gif_command, "-an"),
           "GIF builds one filter_complex chain and mutes the export");

    // Crop: normalized fractions multiplied out by FFmpeg against iw/ih, with
    // every term floored to an even number of pixels for 4:2:0 chroma.
    expect(wam::cropFilter(wam::CropRect{}).empty(),
           "a whole-frame rectangle produces no crop filter at all");
    expect(!wam::CropRect{}.active(),
           "a whole-frame rectangle is not an active crop");
    expect(wam::cropFilter(wam::CropRect{0.25, 0.5, 0.5, 0.25}) ==
               "crop=w=floor(iw*0.5/2)*2:h=floor(ih*0.25/2)*2:"
               "x=floor(iw*0.25/2)*2:y=floor(ih*0.5/2)*2",
           "the crop filter rounds width, height AND both offsets down to even");

    wam::EditOptions cropped = baseline;
    cropped.crop = wam::CropRect{0.25, 0.5, 0.5, 0.25};
    const auto cropped_command = wam::buildExportProcess("ffmpeg", cropped);
    const auto filter = std::find(cropped_command.arguments.begin(),
                                  cropped_command.arguments.end(),
                                  "-filter:v");
    expect(filter != cropped_command.arguments.end() &&
               std::next(filter) != cropped_command.arguments.end() &&
               std::next(filter)->find(",crop=") <
                   std::next(filter)->rfind(",setpts=PTS/2"),
           "crop is composed BEFORE the retime in the video filter chain");
  }

#ifdef __APPLE__
  {
    wam::EditOptions edit = options;
    edit.rotation = 270;
    edit.flip_vertical = true;
    edit.crop = {0.25, 0.5, 0.5, 0.25};
    wam::ExportSource source;
    source.gpu = true;
    source.chapters = "";
    source.pixel_width = 64;
    source.pixel_height = 45;
    const auto line = [&](wam::ExportFormat format) {
      edit.format = format;
      std::string text;
      for (const auto& argument : wam::buildExportProcess("ffmpeg", edit, source).arguments)
        text += argument + " ";
      return text;
    };
    const auto has = [](const std::string& text, const char* part) {
      return text.find(part) != std::string::npos;
    };
    for (const auto format : {wam::ExportFormat::Mp4H264, wam::ExportFormat::Mp4Hevc,
                              wam::ExportFormat::MkvCopy}) {
      const std::string command = line(format);
      expect(has(command, "-threads 1 -hwaccel videotoolbox -hwaccel_output_format "
                          "videotoolbox_vld -i ") &&
                 has(command, "-pix_fmt videotoolbox_vld") && !has(command, "yuv420p"),
             "the picture is never copied to memory");
      expect(has(command, ",transpose_vt=cclock_flip,crop=w=floor(iw*0.5/2)*2:"
                          "h=floor(ih*0.25/2)*2:x=floor(iw*0.25/2)*2:y=floor(ih*0.5/2)*2,"
                          "scale_vt=w=floor(iw*0.5/2)*2:h=floor(ih*0.25/2)*2,"
                          "setsar=45/64:max=100000,setpts="),
             "every edit has its filter there, and the turned pixels their shape: " + command);
    }
    // A phone's picture, stored on its side: one turn for its own and the one
    // asked for (here 270 and a flip), and none that is undone again.
    source.turned = true;
    source.turn = {0, 1, -1, 0};
    source.stored_crop = "scale_vt=w=8:h=6,";
    std::string upright = line(wam::ExportFormat::Mp4H264);
    expect(has(upright, "-display_rotation 0 -i ") &&
               has(upright, ",scale_vt=w=8:h=6,transpose_vt=vflip,crop=") &&
               has(upright, "setsar=64/45:"),
           "the file's crop, then one turn: " + upright);
    edit.flip_vertical = false;
    upright = line(wam::ExportFormat::Mp4H264);
    expect(!has(upright, "transpose_vt") && has(upright, "setsar=64/45:"),
           "a turn that undoes the file's leaves nothing to do: " + upright);
    edit.flip_vertical = true;
    source.turned = false;
    source.turn = {};
    source.stored_crop.clear();
    // FFmpeg may never end when its video encoder is stopped by an output -t.
    edit.speed = 1.0;
    const std::string cut = line(wam::ExportFormat::Mp4H264);
    expect(cut.find("-t ") == cut.rfind("-t ") && cut.find("-t ") < cut.find("-i ") &&
               has(cut, ",atrim=end=6 ") && has(cut, "-map_chapters -1") &&
               has(cut, "-bsf:v noise=drop=gte(pts*tb+0.0000005\\,6) -bsf:a noise=drop="),
           "filters end the export at Out, not an output -t: " + cut);
    source.chapters = ";FFMETADATA1\n[CHAPTER]\nSTART=0\nEND=5\n";
    expect(has(line(wam::ExportFormat::Mp4H264), "-f ffmetadata -i data:,;FFMETADATA1") &&
               has(line(wam::ExportFormat::Mp4H264), "-map_chapters 1"),
           "chapters come cut already");
    source.chapters.reset();
    expect(has(line(wam::ExportFormat::Mp4H264), "-t 6 -c:v"),
           "chapters nobody could list are cut by -t");
    source.chapters = "";
    // HDR: kept by HEVC alone, in 10 bits; anything else is converted, and on
    // the GPU even when the picture was decoded in memory.
    const auto kept = [&](const std::string& command) {
      return has(command, "-profile:v main10") && !has(command, "bt709");
    };
    const auto converted = [&](const std::string& command, const char* in) {
      const auto curve = command.find(std::string(in) + "scale_vt=color_matrix=bt709:color_primaries=bt709:"
                                                        "color_transfer=iec61966-2-1,");
      return curve != std::string::npos && !has(command, "main10") &&
             has(command, "sidedata=mode=delete:type=MASTERING_DISPLAY_METADATA,") &&
             (has(command, "color_transfer=bt709,setparams=") != has(command, "-loop 0"));
    };
    source.hdr = source.deep = true;
    for (const bool gpu : {true, false}) {
      source.gpu = gpu;
      const char* in = gpu ? "," : ",scale=out_range=tv,format=p010le,hwupload,";
      edit.keep_hdr = true;
      const std::string hevc_kept = line(wam::ExportFormat::Mp4Hevc);
      expect(kept(hevc_kept) && has(hevc_kept, gpu ? "-pix_fmt videotoolbox_vld" : "-pix_fmt p010le"),
             "HEVC keeps HDR: " + hevc_kept);
      for (const auto format : {wam::ExportFormat::Mp4H264, wam::ExportFormat::MkvCopy, wam::ExportFormat::WebmVp9,
                                wam::ExportFormat::Gif}) {
        const bool encoded_in_memory = format == wam::ExportFormat::WebmVp9 || format == wam::ExportFormat::Gif;
        const std::string command = line(format);
        expect(converted(command, encoded_in_memory ? ",scale=out_range=tv,format=p010le,hwupload," : in) &&
                   has(command, "hwdownload") == encoded_in_memory &&
                   has(command, "-filter_hw_device vt") == (encoded_in_memory || !gpu),
               "everything else becomes SDR: " + command);
      }
      edit.keep_hdr = false;
      expect(converted(line(wam::ExportFormat::Mp4Hevc), in) &&
                 has(line(wam::ExportFormat::Mp4Hevc), "-profile:v main "),
             "HEVC does when asked: " + line(wam::ExportFormat::Mp4Hevc));
    }
    edit.keep_hdr = true;
    edit.speed = 1.0;
    wam::EditOptions copied = edit;
    copied.format = wam::ExportFormat::MkvCopy;
    copied.rotation = 0;
    copied.flip_vertical = false;
    copied.crop = {};
    std::string copy_line;
    for (const auto& argument : wam::buildExportProcess("ffmpeg", copied, source).arguments) copy_line += argument + " ";
    expect(wam::exportUsesStreamCopy(copied) && !has(copy_line, "scale_vt") && !has(copy_line, "hw_device"),
           "a copy keeps what there is");
    source.gpu = false;
    source.colours = "bt2020nc/bt2020/smpte2084";
    source.colours_lost = true;
    for (const auto format : {wam::ExportFormat::Mp4Hevc, wam::ExportFormat::Mp4H264, wam::ExportFormat::Gif})
      expect(has(line(format), "setparams=colorspace=bt2020nc:color_primaries=bt2020:color_trc=smpte2084,trim="),
             "colours that only the container names are given back: " + line(format));
    source.colours_lost = false;
    // AV1 in the release: decoded on the GPU even for a format encoded in
    // memory, and then copied there.
    source.gpu_only = true;
    for (const auto format : {wam::ExportFormat::WebmVp9, wam::ExportFormat::Gif, wam::ExportFormat::Mp4H264})
      expect(has(line(format), "-threads 1 -hwaccel videotoolbox -i "),
             "AV1 is decoded where it can be: " + line(format));
    source.gpu_only = false;
    source.hdr = source.deep = false;
    source.gpu = true;
    for (const auto format : {wam::ExportFormat::WebmVp9, wam::ExportFormat::Gif})
      expect(!has(line(format), "hwaccel") && !has(line(format), "_vt"),
             "WebM and GIF, encoded in memory, are decoded there");
  }
#endif

  {
    wam::EditOptions unicode_options;
    unicode_options.input = std::filesystem::path(u8"/tmp/媒体 source.mov");
    unicode_options.output = std::filesystem::path(u8"/tmp/完成 video.mp4");
    const auto unicode_process =
        wam::buildExportProcess(std::filesystem::path(u8"/tmp/工具/ffmpeg"),
                                unicode_options);
    const auto input_utf8 = unicode_options.input.u8string();
    const std::string expected_input(
        reinterpret_cast<const char*>(input_utf8.data()), input_utf8.size());
    const auto output_utf8 = unicode_options.output.u8string();
    const std::string expected_output(
        reinterpret_cast<const char*>(output_utf8.data()), output_utf8.size());
    expect(std::find(unicode_process.arguments.begin(),
                     unicode_process.arguments.end(), expected_input) !=
               unicode_process.arguments.end(),
           "export command preserves a Unicode input path as UTF-8");
    expect(std::find(unicode_process.arguments.begin(),
                     unicode_process.arguments.end(), expected_output) !=
               unicode_process.arguments.end(),
           "export command preserves a Unicode output path as UTF-8");
  }

  {
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    const auto directory = std::filesystem::temp_directory_path() /
                           ("wam-export-transaction-test-" +
                            std::to_string(stamp));
    std::filesystem::create_directories(directory);
    const auto destination = directory / "existing.mp4";
    writeFile(destination, "original destination");

    std::string staging_error;
    auto empty_staging =
        wam::reserveExportStagingFile(destination, &staging_error);
    expect(!empty_staging.empty() && empty_staging.parent_path() == directory,
           "staging file is reserved beside the destination");
    expect(empty_staging.extension() == ".mp4",
           "staging file keeps an MP4 extension for muxer detection");
    expect(readFile(destination) == "original destination",
           "reserving staging leaves an existing destination untouched");
    std::string commit_error;
    expect(!wam::commitExportStagingFile(empty_staging, destination,
                                         &commit_error),
           "an empty staging file cannot be committed");
    expect(readFile(destination) == "original destination",
           "failed validation leaves the destination untouched");
    wam::removeExportStagingFile(empty_staging);

    auto completed_staging =
        wam::reserveExportStagingFile(destination, &staging_error);
    writeFile(completed_staging, "complete encoded media");
    expect(wam::commitExportStagingFile(completed_staging, destination,
                                        &commit_error),
           "a non-empty staged export commits successfully");
    expect(readFile(destination) == "complete encoded media",
           "commit atomically replaces the destination contents");
    expect(!std::filesystem::exists(completed_staging),
           "successful commit consumes the staging file");

    // The overwrite question is answered before the job runs. Only the file
    // it was about may be replaced.
    const auto save = [&](const std::string& contents, auto replaces) {
      const auto staging = wam::reserveExportStagingFile(destination, nullptr);
      writeFile(staging, contents);
      return wam::saveStagedFile(staging, destination, replaces);
    };
    const auto agreed = wam::lastWritten(destination);
    expect(agreed && save("second", agreed) == destination &&
               readFile(destination) == "second",
           "the file agreed to is replaced");
    // Some file systems stamp only whole seconds, or clock ticks.
    std::filesystem::last_write_time(destination, *agreed + std::chrono::seconds(2));
    expect(save("third", agreed) == directory / "existing 2.mp4" &&
               readFile(destination) == "second" &&
               readFile(directory / "existing 2.mp4") == "third",
           "a file changed since the question is kept");
    expect(save("fourth", std::optional<std::filesystem::file_time_type>{}) ==
                   directory / "existing 3.mp4" &&
               readFile(directory / "existing 2.mp4") == "third",
           "a file created since the question is kept");
    std::filesystem::remove(destination);
    expect(save("fifth", agreed) == destination && readFile(destination) == "fifth",
           "a destination that has gone is saved under its own name");
    std::filesystem::remove_all(directory);
  }

  {
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    const auto output = std::filesystem::temp_directory_path() /
                        ("wam-structured-process-" + std::to_string(stamp));
    const std::string literal = "%WAM_DIRECT_PROCESS_SENTINEL%";
    wam::ProcessCommand child;
    child.executable = std::filesystem::absolute(argv[0]);
    child.arguments = {"--structured-child", output.string(), literal};
    wam::BackgroundJob job;
    expect(job.start("structured argument test", std::move(child)),
           "structured process starts");
    job.wait();
    expect(job.succeeded(), "structured process exits successfully");
    expect(readFile(output) == literal,
           "structured process preserves percent-delimited arguments literally");
    std::filesystem::remove(output);
  }

  {
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    const auto directory = std::filesystem::temp_directory_path() /
                           ("wam-structured-cancel-" +
                            std::to_string(stamp));
    std::filesystem::create_directories(directory);
    const auto destination = directory / "existing.mp4";
    writeFile(destination, "keep me");
    std::string staging_error;
    const auto staging =
        wam::reserveExportStagingFile(destination, &staging_error);
    wam::ProcessCommand child;
    child.executable = std::filesystem::absolute(argv[0]);
    const auto started_marker = directory / "child-started";
    child.arguments = {"--structured-slow-child", started_marker.string()};
    wam::BackgroundJob job;
    expect(!staging.empty() && job.start("structured cancellation", child),
           "cancellable structured process starts with staging reserved");
    expect(waitForFile(started_marker, kPatience),
           "structured child starts before cancellation");
    const auto started_at = std::chrono::steady_clock::now();
    job.cancel();
    job.wait();
    wam::removeExportStagingFile(staging);
    expect(!job.succeeded(), "cancelled structured process does not succeed");
    expect(std::chrono::steady_clock::now() - started_at <
               kPatience,
           "structured process cancellation is bounded");
    expect(!std::filesystem::exists(staging),
           "cancel cleanup removes the staging file");
    expect(readFile(destination) == "keep me",
           "cancel cleanup leaves the destination untouched");

    const auto retry_output = directory / "retry.txt";
    wam::ProcessCommand retry;
    retry.executable = std::filesystem::absolute(argv[0]);
    retry.arguments = {"--structured-child", retry_output.string(),
                       "reused after cancellation"};
    expect(job.start("reuse after cancellation", std::move(retry)),
           "a cancelled job can be reused");
    job.wait();
    expect(job.succeeded() &&
               readFile(retry_output) == "reused after cancellation",
           "job reuse clears the previous cancellation request");
    std::filesystem::remove_all(directory);
  }

  {
    wam::BackgroundJob job;
#ifdef _WIN32
    const wam::ProcessCommand long_command{"ping", {"-n", "300", "127.0.0.1"}};
#else
    // Exercise the force-kill deadline as well as graceful SIGTERM: both the
    // shell and sleep inherit an ignored TERM disposition. The marker is
    // written only after the trap is installed.
    const auto started_marker =
        std::filesystem::temp_directory_path() /
        ("wam-cancel-started-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()));
    const wam::ProcessCommand long_command{
        "/bin/sh",
        {"-c", "trap '' TERM; echo started > \"$0\"; sleep 300",
         started_marker.string()}};
#endif
    expect(job.start("cancellation test", long_command), "background job starts");
    expect(!job.start("overlapping test", long_command),
           "background job refuses overlapping work");
#ifndef _WIN32
    expect(waitForFile(started_marker, kPatience),
           "TERM-ignoring shell starts before cancellation");
    std::filesystem::remove(started_marker);
#endif
    const auto started_at = std::chrono::steady_clock::now();
    job.cancel();
    expect(waitUntil([&] { return job.finished(); }, kPatience),
           "cancelled job finishes promptly");
    expect(!job.succeeded(), "cancelled job is not successful");
    expect(job.exitCode() == 130,
           "cancelled job reports the canonical cancellation code");
    expect(std::chrono::steady_clock::now() - started_at < kPatience,
           "cancellation is bounded");
  }

  {
    // Race cancel() against start() after running() is published. The first
    // request must never be erased by reusable-worker initialization.
    bool lost_cancellation = false;
    for (int attempt = 0; attempt < 16 && !lost_cancellation; ++attempt) {
      wam::ProcessCommand child;
      child.executable = std::filesystem::absolute(argv[0]);
      child.arguments = {"--structured-slow-child"};
      wam::BackgroundJob job;
      std::atomic<bool> start_returned{false};
      bool started = false;
      std::thread starter([&] {
        started = job.start("publication cancellation", child);
        start_returned.store(true, std::memory_order_release);
      });
      while (!job.running() &&
             !start_returned.load(std::memory_order_acquire))
        std::this_thread::yield();
      if (job.running())
        job.cancel();
      starter.join();

      waitUntil([&] { return job.finished(); }, kPatience);
      lost_cancellation = !started || !job.finished() || job.succeeded() ||
                          job.exitCode() != 130;
      if (!job.finished())
        job.cancel();
      job.wait();
    }
    expect(!lost_cancellation,
           "cancellation published after running is never reset or lost");
  }

#ifndef _WIN32
  {
    // Exercise the very-fast child/setpgid race repeatedly. A child that is
    // already waitable before the parent's setpgid still reports its real
    // successful exit rather than an isolation error.
    for (int attempt = 0; attempt < 64; ++attempt) {
      wam::ProcessCommand child;
      child.executable = std::filesystem::absolute(argv[0]);
      child.arguments = {"--structured-fast-child"};
      wam::BackgroundJob job;
      expect(job.start("fast process-group race", child),
             "fast structured child starts");
      job.wait();
      expect(job.succeeded(), "fast structured child preserves exit zero");
    }
  }

  {
    // For a moment an exiting child is lost to setpgid (ESRCH) and not yet
    // there for waitid. On macOS a few of these 300 are met in that moment.
    int lost = 0;
    for (int attempt = 0; attempt < 300; ++attempt) {
      const int code = attempt % 2 == 0 ? 0 : 7;
      const pid_t child = fork();
      if (child == 0) _exit(code);
      for (volatile int spin = 0; spin < attempt * 100; spin = spin + 1) {
      }
      const auto outcome = wam::detail::superviseChildGroup(
          child, wam::detail::CancellationFlag{}, std::chrono::milliseconds(100), {});
      const auto* exited = std::get_if<wam::detail::ChildExited>(&outcome);
      const auto* unisolated = std::get_if<wam::detail::ChildUnisolated>(&outcome);
      const int status = exited ? exited->status : unisolated ? unisolated->status.value_or(-1) : -1;
      if (status == -1 || wam::detail::normalizedExitCode(status) != code) ++lost;
    }
    expect(lost == 0, std::to_string(lost) + " of 300 exiting children lost their exit code");
  }

  {
    // The process-group leader exits on SIGTERM while its child deliberately
    // ignores TERM. Supervision must keep the leader unreaped until the group
    // SIGKILL so that descendant dies before completion is reported.
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    const auto directory = std::filesystem::temp_directory_path() /
                           ("wam-descendant-cancel-" + std::to_string(stamp));
    std::filesystem::create_directories(directory);
    const auto pid_file = directory / "descendant.pid";
    wam::ProcessCommand child;
    child.executable = std::filesystem::absolute(argv[0]);
    child.arguments = {"--structured-descendant-leader", pid_file.string()};
    wam::BackgroundJob job;
    expect(job.start("descendant cancellation", child),
           "descendant cancellation process starts");
    const bool descendant_started =
        waitForFile(pid_file, kPatience);
    expect(descendant_started, "TERM-ignoring descendant reports its PID");
    const pid_t descendant =
        descendant_started ? static_cast<pid_t>(std::stol(readFile(pid_file)))
                           : -1;
    expect(descendant <= 0 || getpgid(descendant) != getpgrp(),
           "test descendant is isolated from the test runner process group");
    const auto started_at = std::chrono::steady_clock::now();
    job.cancel();
    job.wait();
    const bool descendant_gone =
        descendant > 0 && waitForProcessExit(descendant, kPatience);
    if (descendant > 0 && !descendant_gone)
      kill(descendant, SIGKILL);
    expect(descendant_gone,
           "cancellation reaps a TERM-ignoring process-group descendant");
    expect(!job.succeeded(), "descendant cancellation is not successful");
    expect(job.exitCode() == 130,
           "zero-exiting TERM handler still reports cancellation");
    expect(std::chrono::steady_clock::now() - started_at <
               kPatience,
           "descendant cleanup remains bounded");
    std::filesystem::remove_all(directory);
  }
#endif

  {
    auto started_at = std::chrono::steady_clock::now();
    {
#ifndef _WIN32
      const auto started_marker =
          std::filesystem::temp_directory_path() /
          ("wam-destructor-started-" +
           std::to_string(started_at.time_since_epoch().count()));
#endif
      wam::BackgroundJob job;
#ifdef _WIN32
      expect(job.start("destructor test", {"ping", {"-n", "300", "127.0.0.1"}}),
#else
      expect(job.start("destructor test",
                       {"/bin/sh",
                        {"-c", "echo started > \"$0\"; exec sleep 300",
                         started_marker.string()}}),
#endif
             "destructor test job starts");
#ifndef _WIN32
      expect(waitForFile(started_marker, kPatience),
             "destructor test child starts");
      std::filesystem::remove(started_marker);
#endif
      started_at = std::chrono::steady_clock::now();
    }
    expect(std::chrono::steady_clock::now() - started_at < kPatience,
           "destructor cancels and joins promptly");
  }
#ifndef _WIN32
  {
    // The post-SIGKILL reap is bounded: a child the kernel has not yet torn
    // down (here, one that was never signalled) cannot hold the caller.
    const pid_t child = fork();
    if (child == 0) {
      for (;;) pause();
    }
    expect(child > 0, "fork a child for the bounded reap");
    const auto started = std::chrono::steady_clock::now();
    int status = 0;
    const bool reaped = wam::detail::reapKilledChild(
        child, &status, std::chrono::milliseconds(100));
    const auto elapsed = std::chrono::steady_clock::now() - started;
    expect(!reaped && elapsed < kPatience,
           "a deferred SIGKILL reap returns within its bound");
    kill(child, SIGKILL);
  }
  for (const bool cancel : {true, false}) {
    // A leader that exits on SIGTERM ends supervision at once; the grace
    // period only bounds a leader that ignores the request.
    const pid_t child = fork();
    if (child == 0) {
      setpgid(0, 0);
      for (;;) pause();
    }
    expect(child > 0, "fork a child for prompt termination");
    wam::detail::CancellationFlag cancellation;
    if (cancel) cancellation.request();
    const auto started = std::chrono::steady_clock::now();
    const auto outcome = wam::detail::superviseChildGroup(
        child, cancellation, kUnstopped,
        [cancel] { return !cancel; });
    const auto elapsed = std::chrono::steady_clock::now() - started;
    const auto* terminated =
        std::get_if<wam::detail::ChildTerminated>(&outcome);
    expect(terminated != nullptr &&
               terminated->reason ==
                   (cancel ? wam::detail::ChildTerminated::Reason::Cancelled
                           : wam::detail::ChildTerminated::Reason::Stopped) &&
               terminated->status.has_value(),
           "a terminated child reports why it was stopped and its status");
    expect(elapsed < kPatience,
           "a child that exits on SIGTERM does not wait out the grace period");
  }
#endif

  {
    // Tool resolution order. resolveTool is pure over its probe, so the whole
    // precedence rule is testable without installing anything.
#ifdef _WIN32
    const auto search = wam::executableSearch("FFmpeg", "ffmpeg.exe", nullptr);
#else
    const auto search = wam::executableSearch("FFmpeg", "ffmpeg", nullptr);
#endif
    expect(search.candidates.size() >= 2,
           "an executable search probes more than one location");

    const auto index = [&search](std::string_view fragment) {
      for (std::size_t i = 0; i < search.candidates.size(); ++i) {
        if (search.candidates[i].string().find(fragment) != std::string::npos)
          return static_cast<long>(i);
      }
      return -1L;
    };

#ifndef _WIN32
    const long homebrew = index("/opt/homebrew/bin/");
    const long local = index("/usr/local/bin/");
    const long macports = index("/opt/local/bin/");
    expect(homebrew >= 0 && local > homebrew && macports > local,
           "standard install prefixes are probed in a stable order");
    // Everything WAM ships or a developer stages must outrank the host.
    expect(homebrew > 0,
           "a packaged/development runtime is probed before any host install");
#endif

    // First acceptance wins, and nothing after it is probed.
    std::vector<std::filesystem::path> probed;
    const auto accept_second = [&probed, &search](
                                   const std::filesystem::path& candidate) {
      probed.push_back(candidate);
      return search.candidates.size() > 1 && candidate == search.candidates[1];
    };
    const auto resolved = wam::resolveTool(search, accept_second);
    expect(search.candidates.size() < 2 || resolved == search.candidates[1],
           "resolution returns the first accepted candidate");
    expect(probed.size() == 2, "resolution stops at the first match");

    expect(wam::resolveTool(search,
                            [](const std::filesystem::path&) { return false; })
               .empty(),
           "a search that matches nothing resolves to an empty path");

    const auto failure = wam::toolSearchFailure(search);
    expect(failure.find("FFmpeg") != std::string::npos,
           "a failure names the tool");
    expect(failure.find(search.file) != std::string::npos,
           "a failure names the file that was looked for");
    expect(failure.find(search.candidates.front().string()) !=
               std::string::npos,
           "a failure lists where WAM looked");

    const auto model = wam::captionModelSearch(nullptr);
    expect(!model.candidates.empty(),
           "the caption model has at least one known location");
    expect(index("ggml-base.bin") < 0,
           "the model is not searched for on the executable path");
    expect(model.candidates.front().filename() == "ggml-base.bin",
           "the model search looks for the pinned model file");
    expect(wam::resolveTool(model, [](const std::filesystem::path& path) {
             return path.filename() == "ggml-base.en.bin";
           }).filename() == "ggml-base.en.bin",
           "an app folder with only the older English model still captions");
  }

  std::cout << "jobs tests passed\n";
  return failures == 0 ? 0 : 1;
}
