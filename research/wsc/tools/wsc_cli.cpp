// wsc — command-line encoder/decoder for the WAM Screen Codec research format.
//   wsc encode -s WxH [-c 3|4] [-r N/D] [-g keyint] [--tile 32|64] [--slices N] [-t threads]
//              [--palette N] [--no-search] [--stats] -i in.raw|- -o out.wsc
//   wsc encode --y4m -i in.y4m -o out.wsc        (8-bit 4:4:4 only; planes coded as channels)
//   wsc decode [-t threads] [--y4m] -i in.wsc -o out.raw|-
//   wsc info in.wsc
// Raw input is interleaved 8-bit, 3 or 4 channels (rgb24/bgr24/rgba/bgra: any order with the
// "green" channel second). PNG directory: ffmpeg -i %05d.png -f rawvideo -pix_fmt rgb24 - | wsc encode ...
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <string>
#include <vector>

#include "wsc/wsc.h"

namespace {

[[noreturn]] void die(const std::string& m) {
  std::fprintf(stderr, "wsc: %s\n", m.c_str());
  std::exit(1);
}

FILE* open_in(const std::string& p) {
  FILE* f = p == "-" ? stdin : std::fopen(p.c_str(), "rb");
  if (!f) die("cannot open " + p);
  return f;
}
FILE* open_out(const std::string& p) {
  FILE* f = p == "-" ? stdout : std::fopen(p.c_str(), "wb");
  if (!f) die("cannot create " + p);
  return f;
}
bool read_exact(FILE* f, uint8_t* d, size_t n) { return std::fread(d, 1, n, f) == n; }
void write_all(FILE* f, const uint8_t* d, size_t n) {
  if (std::fwrite(d, 1, n, f) != n) die("write failed");
}
double now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Minimal y4m: "YUV4MPEG2 W.. H.. F.. C444 ..." then "FRAME...\n" + 3 planes.
bool y4m_header(FILE* f, wsc::StreamInfo& s) {
  std::string line;
  for (int c; (c = std::fgetc(f)) != EOF && c != '\n';) line += char(c);
  if (line.rfind("YUV4MPEG2 ", 0) != 0) return false;
  bool c444 = false;
  size_t i = 9;
  while (i < line.size()) {
    size_t j = line.find(' ', i + 1);
    std::string tok = line.substr(i + 1, j == std::string::npos ? std::string::npos : j - i - 1);
    if (!tok.empty()) {
      if (tok[0] == 'W') s.width = uint32_t(std::strtoul(tok.c_str() + 1, nullptr, 10));
      if (tok[0] == 'H') s.height = uint32_t(std::strtoul(tok.c_str() + 1, nullptr, 10));
      if (tok[0] == 'F') std::sscanf(tok.c_str() + 1, "%u:%u", &s.fps_num, &s.fps_den);
      if (tok[0] == 'C') c444 = tok == "C444";
    }
    if (j == std::string::npos) break;
    i = j;
  }
  if (!c444) die("y4m: only C444 (8-bit 4:4:4) is supported");
  s.channels = 3;
  return true;
}
bool y4m_frame(FILE* f, std::vector<uint8_t>& planar, std::vector<uint8_t>& inter, size_t px) {
  std::string line;
  int c;
  while ((c = std::fgetc(f)) != EOF && c != '\n') line += char(c);
  if (c == EOF) return false;
  if (line.rfind("FRAME", 0) != 0) die("y4m: bad FRAME marker");
  if (!read_exact(f, planar.data(), px * 3)) die("y4m: truncated frame");
  for (size_t i = 0; i < px; i++)  // Y is the reference ("green") channel
    inter[i * 3] = planar[px + i], inter[i * 3 + 1] = planar[i], inter[i * 3 + 2] = planar[2 * px + i];
  return true;
}

int encode(int argc, char** argv) {
  wsc::StreamInfo s;
  wsc::EncoderConfig cfg;
  std::string in = "-", out;
  bool y4m = false, stats = false;
  for (int i = 2; i < argc; i++) {
    std::string a = argv[i];
    auto val = [&]() -> std::string {
      if (i + 1 >= argc) die("missing value for " + a);
      return argv[++i];
    };
    if (a == "-s") {
      if (std::sscanf(val().c_str(), "%ux%u", &s.width, &s.height) != 2) die("bad -s");
    } else if (a == "-c") s.channels = uint32_t(std::stoul(val()));
    else if (a == "-r") {
      if (std::sscanf(val().c_str(), "%u/%u", &s.fps_num, &s.fps_den) < 1) die("bad -r");
    } else if (a == "-g") s.keyint = uint32_t(std::stoul(val()));
    else if (a == "--tile") { auto t = std::stoul(val()); s.tile_log2 = t == 64 ? 6 : t == 16 ? 4 : 5; }
    else if (a == "--slices") cfg.slices = uint32_t(std::stoul(val()));
    else if (a == "-t") cfg.threads = uint32_t(std::stoul(val()));
    else if (a == "--palette") cfg.palette_max = uint32_t(std::stoul(val()));
    else if (a == "--no-search") cfg.motion_search = false;
    else if (a == "--y4m") y4m = true;
    else if (a == "--stats") stats = true;
    else if (a == "-i") in = val();
    else if (a == "-o") out = val();
    else die("unknown option " + a);
  }
  if (out.empty()) die("-o required");
  FILE* fi = open_in(in);
  if (y4m && !y4m_header(fi, s)) die("not a y4m stream");
  wsc::Encoder enc(s, cfg);
  FILE* fo = open_out(out);
  std::vector<uint8_t> buf = enc.header();
  write_all(fo, buf.data(), buf.size());
  const size_t px = size_t(s.width) * s.height, fb = px * s.channels;
  std::vector<uint8_t> frame(fb), planar(y4m ? px * 3 : 0);
  double t_codec = 0;
  uint64_t total = buf.size(), nframes = 0, modes[6] = {}, tables = 0;
  double coded[5] = {}, secs[5] = {};
  // Read-ahead on a second thread so file I/O overlaps encoding (as ffmpeg's demuxer thread does).
  std::vector<uint8_t> next(fb);
  auto read_one = [&](std::vector<uint8_t>& dst) {
    return y4m ? y4m_frame(fi, planar, dst, px) : read_exact(fi, dst.data(), fb);
  };
  bool have = read_one(frame);
  while (have) {
    std::future<bool> ahead = std::async(std::launch::async, [&] { return read_one(next); });
    buf.clear();
    double t0 = now();
    wsc::FrameStats st = enc.encode(frame.data(), buf);
    t_codec += now() - t0;
    for (int m = 0; m < 6; m++) modes[m] += st.tiles[m];
    for (int g = 0; g < 5; g++) coded[g] += st.coded[g];
    tables += st.table_bytes;
    for (int k = 0; k < 5; k++) secs[k] += st.seconds[k];
    write_all(fo, buf.data(), buf.size());
    total += buf.size();
    nframes++;
    have = ahead.get();
    std::swap(frame, next);
  }
  buf = enc.finish();
  write_all(fo, buf.data(), buf.size());
  total += buf.size();
  if (fo != stdout) std::fclose(fo);
  if (stats) {
    std::fprintf(stderr, "frames=%llu bytes=%llu codec_s=%.4f codec_fps=%.2f\n", (unsigned long long)nframes,
                 (unsigned long long)total, t_codec, t_codec > 0 ? double(nframes) / t_codec : 0.0);
    std::fprintf(stderr, "tiles skip=%llu move=%llu solid=%llu palette=%llu intra=%llu inter=%llu\n",
                 (unsigned long long)modes[0], (unsigned long long)modes[1], (unsigned long long)modes[2],
                 (unsigned long long)modes[3], (unsigned long long)modes[4], (unsigned long long)modes[5]);
    std::fprintf(stderr, "bytes side=%.0f solid=%.0f palette=%.0f intra=%.0f inter=%.0f tables=%llu\n", coded[0],
                 coded[1], coded[2], coded[3], coded[4], (unsigned long long)tables);
    std::fprintf(stderr, "seconds detect=%.3f search=%.3f model=%.3f tables=%.3f entropy+assembly=%.3f\n", secs[0],
                 secs[1], secs[2], secs[3], secs[4]);
  }
  return 0;
}

std::vector<uint8_t> slurp(const std::string& p) {
  FILE* f = open_in(p);
  std::vector<uint8_t> d;
  uint8_t tmp[1 << 16];
  for (size_t n; (n = std::fread(tmp, 1, sizeof tmp, f)) > 0;) d.insert(d.end(), tmp, tmp + n);
  if (f != stdin) std::fclose(f);
  return d;
}

int decode(int argc, char** argv) {
  std::string in, out = "-";
  uint32_t threads = 1;
  bool y4m = false, stats = false;
  for (int i = 2; i < argc; i++) {
    std::string a = argv[i];
    if (a == "-i" && i + 1 < argc) in = argv[++i];
    else if (a == "-o" && i + 1 < argc) out = argv[++i];
    else if (a == "-t" && i + 1 < argc) threads = uint32_t(std::stoul(argv[++i]));
    else if (a == "--y4m") y4m = true;
    else if (a == "--stats") stats = true;
    else die("unknown option " + a);
  }
  if (in.empty()) die("-i required");
  // Streaming read: header, then one frame record at a time.
  FILE* fi = open_in(in);
  std::vector<uint8_t> hdr(wsc::Decoder::kHeaderSize);
  if (!read_exact(fi, hdr.data(), hdr.size())) die("truncated header");
  wsc::Decoder dec;
  if (!dec.open(hdr.data(), hdr.size())) die(dec.error());
  const wsc::StreamInfo& s = dec.info();
  const size_t px = size_t(s.width) * s.height, fb = px * s.channels;
  if (y4m && s.channels != 3) die("--y4m needs a 3-channel stream");
  std::vector<uint8_t> rec(wsc::Decoder::kFrameHeaderSize), frame(fb), planar(y4m ? fb : 0);
  FILE* fo = open_out(out);
  if (y4m) {
    std::string h = "YUV4MPEG2 W" + std::to_string(s.width) + " H" + std::to_string(s.height) + " F" +
                    std::to_string(s.fps_num) + ":" + std::to_string(s.fps_den) + " Ip A1:1 C444\n";
    write_all(fo, reinterpret_cast<const uint8_t*>(h.data()), h.size());
  }
  double t_codec = 0;
  uint64_t n = 0;
  for (;;) {
    size_t got = std::fread(rec.data(), 1, wsc::Decoder::kFrameHeaderSize, fi);
    if (got >= 4 && !std::memcmp(rec.data(), "WSCI", 4)) break;  // index: end of frames
    if (got == 0) break;                                       // no index: recording cut at a frame boundary
    uint32_t pl;
    bool key;
    if (got != rec.size() || !dec.frame_header(rec.data(), rec.size(), pl, key)) die("bad or truncated frame record");
    if (pl > (1u << 30)) die("frame payload too large");
    rec.resize(wsc::Decoder::kFrameHeaderSize + pl);
    if (!read_exact(fi, rec.data() + wsc::Decoder::kFrameHeaderSize, pl)) die("truncated frame");
    double t0 = now();
    if (!dec.decode(rec.data(), rec.size(), frame.data(), threads)) die("frame " + std::to_string(n) + ": " + dec.error());
    t_codec += now() - t0;
    rec.resize(wsc::Decoder::kFrameHeaderSize);
    if (y4m) {
      static const char fr[] = "FRAME\n";
      write_all(fo, reinterpret_cast<const uint8_t*>(fr), 6);
      for (size_t i = 0; i < px; i++)
        planar[i] = frame[i * 3 + 1], planar[px + i] = frame[i * 3], planar[2 * px + i] = frame[i * 3 + 2];
      write_all(fo, planar.data(), fb);
    } else {
      write_all(fo, frame.data(), fb);
    }
    n++;
  }
  if (fo != stdout) std::fclose(fo);
  if (stats)
    std::fprintf(stderr, "frames=%llu codec_s=%.4f codec_fps=%.2f\n", (unsigned long long)n, t_codec,
                 t_codec > 0 ? double(n) / t_codec : 0.0);
  return 0;
}

int info(int argc, char** argv) {
  if (argc < 3) die("usage: wsc info file.wsc");
  std::vector<uint8_t> d = slurp(argv[2]);
  wsc::Decoder dec;
  if (!dec.open(d.data(), d.size())) die(dec.error());
  const wsc::StreamInfo& s = dec.info();
  std::vector<uint64_t> off;
  std::vector<uint8_t> key;
  std::string err;
  bool idx = wsc::read_index(d.data(), d.size(), off, key, err);
  size_t nk = 0;
  for (uint8_t k : key) nk += k;
  std::printf("%ux%u ch=%u tile=%u fps=%u/%u keyint=%u bytes=%zu\n", s.width, s.height, s.channels,
              1u << s.tile_log2, s.fps_num, s.fps_den, s.keyint, d.size());
  if (idx)
    std::printf("index: %zu frames, %zu keyframes\n", off.size(), nk);
  else
    std::printf("index: none (%s)\n", err.c_str());
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) die("usage: wsc encode|decode|info ...");
  std::string cmd = argv[1];
  try {
    if (cmd == "encode") return encode(argc, argv);
    if (cmd == "decode") return decode(argc, argv);
    if (cmd == "info") return info(argc, argv);
  } catch (const std::exception& e) {
    die(e.what());
  }
  die("unknown command " + cmd);
}
