// WSC tests: seeded property-style round trips, determinism across thread counts,
// truncation/corruption must fail cleanly, and a CRC-fixing mutation fuzz loop.
//   wsc_test [iterations-scale]   (default 1; run under -DWSC_SANITIZE=ON)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "wsc/wsc.h"

namespace {

int g_fail = 0;
#define CHECK(c, ...)                                   \
  do {                                                  \
    if (!(c)) {                                         \
      std::printf("FAIL %s:%d: %s ", __FILE__, __LINE__, #c); \
      std::printf(__VA_ARGS__);                         \
      std::printf("\n");                                \
      if (++g_fail > 20) std::exit(1);                  \
    }                                                   \
  } while (0)

struct Rng {
  uint64_t s;
  uint64_t next() {
    s += 0x9E3779B97F4A7C15ull;
    uint64_t z = s;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  uint32_t below(uint32_t n) { return n ? uint32_t(next() % n) : 0; }
  int range(int a, int b) { return a + int(below(uint32_t(b - a + 1))); }
};

struct Seq {
  wsc::StreamInfo info;
  wsc::EncoderConfig cfg;
  std::vector<std::vector<uint8_t>> frames;
};

void put_px(std::vector<uint8_t>& f, const wsc::StreamInfo& s, int x, int y, const uint8_t* c) {
  std::memcpy(&f[(size_t(y) * s.width + size_t(x)) * s.channels], c, s.channels);
}

// Paint a random rectangle with one of: solid, small palette pattern ("text"), noise, gradient.
void paint(Rng& r, std::vector<uint8_t>& f, const wsc::StreamInfo& s) {
  int W = int(s.width), H = int(s.height), C = int(s.channels);
  int x0 = r.range(0, W - 1), y0 = r.range(0, H - 1);
  int w = r.range(1, std::max(1, W / 2)), h = r.range(1, std::max(1, H / 2));
  int kind = r.range(0, 3);
  uint8_t pal[8][4];
  int np = r.range(2, 8);
  for (auto& p : pal)
    for (auto& c : p) c = uint8_t(r.next());
  for (int y = y0; y < std::min(H, y0 + h); y++)
    for (int x = x0; x < std::min(W, x0 + w); x++) {
      uint8_t c[4];
      if (kind == 0) std::memcpy(c, pal[0], 4);
      else if (kind == 1) std::memcpy(c, pal[r.below(10) < 7 ? 0 : r.below(uint32_t(np))], 4);
      else if (kind == 2) for (int k = 0; k < C; k++) c[k] = uint8_t(r.next());
      else for (int k = 0; k < C; k++) c[k] = uint8_t(pal[0][k] + (x - x0) * (k + 1) + (y - y0) + int(r.below(3)));
      put_px(f, s, x, y, c);
    }
}

Seq make_seq(uint64_t seed, bool big = false) {
  Rng r{seed};
  Seq q;
  q.info.width = big ? uint32_t(r.range(150, 400)) : uint32_t(r.range(1, 140));
  q.info.height = big ? uint32_t(r.range(100, 300)) : uint32_t(r.range(1, 110));
  q.info.channels = r.below(3) ? 3 : 4;
  q.info.tile_log2 = 4 + r.below(3);
  q.info.keyint = r.below(4) ? uint32_t(r.range(0, 6)) : 0;
  q.cfg.slices = uint32_t(r.range(1, 9));
  q.cfg.threads = uint32_t(r.range(1, 4));
  q.cfg.palette_max = uint32_t(r.range(2, 254));
  q.cfg.motion_search = r.below(5) != 0;
  const auto& s = q.info;
  size_t fb = size_t(s.width) * s.height * s.channels;
  std::vector<uint8_t> f(fb);
  for (auto& b : f) b = uint8_t(r.below(4) * 60);
  for (int k = r.range(1, 8); k-- > 0;) paint(r, f, s);
  int n = r.range(1, 10);
  for (int i = 0; i < n; i++) {
    q.frames.push_back(f);
    int op = r.range(0, 9);
    std::vector<uint8_t> g = f;
    if (op <= 2) {  // scroll/translate a region (exercise MOVE and INTER)
      int W = int(s.width), H = int(s.height), dx = r.range(-40, 40), dy = r.range(-40, 40);
      for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
          int sx = x + dx, sy = y + dy;
          if (sx >= 0 && sy >= 0 && sx < W && sy < H)
            std::memcpy(&g[(size_t(y) * W + x) * s.channels], &f[(size_t(sy) * W + sx) * s.channels], s.channels);
        }
      if (r.below(2)) paint(r, g, s);
    } else if (op <= 5) {
      paint(r, g, s);
    } else if (op == 6) {  // sparse noise
      for (int k = r.range(1, 20); k-- > 0;) g[r.below(uint32_t(fb))] ^= uint8_t(1 + r.below(255));
    } else if (op == 7) {
      for (auto& b : g) b = uint8_t(r.next());
    }  // else: identical frame
    f = g;
  }
  return q;
}

bool same(const std::vector<std::vector<uint8_t>>& a, const std::vector<std::vector<uint8_t>>& b) {
  return a == b;
}

std::vector<uint8_t> encode_counting(const Seq& q, uint64_t* modes) {
  wsc::Encoder e(q.info, q.cfg);
  std::vector<uint8_t> o = e.header();
  for (auto& f : q.frames) {
    wsc::FrameStats st = e.encode(f.data(), o);
    for (int m = 0; m < 6; m++) modes[m] += st.tiles[m];
  }
  auto t = e.finish();
  o.insert(o.end(), t.begin(), t.end());
  return o;
}

void test_roundtrip(int scale) {
  int n = 300 * scale;
  uint64_t modes[6] = {};
  for (int i = 0; i < n; i++) {
    Seq q = make_seq(1000 + uint64_t(i), i % 10 == 0);
    auto enc = encode_counting(q, modes);
    CHECK(enc == wsc::encode_all(q.info, q.cfg, q.frames), "seed %d: encode_all differs", 1000 + i);
    std::vector<std::vector<uint8_t>> dec;
    std::string err;
    bool ok = wsc::decode_all(enc.data(), enc.size(), dec, err, uint32_t(1 + i % 3));
    CHECK(ok, "seed %d: %s", 1000 + i, err.c_str());
    CHECK(ok && same(dec, q.frames), "seed %d: mismatch (%ux%u ch%u)", 1000 + i, q.info.width, q.info.height,
          q.info.channels);
    // Determinism: output must not depend on the thread count.
    wsc::EncoderConfig c1 = q.cfg;
    c1.threads = c1.threads == 1 ? 4 : 1;
    CHECK(wsc::encode_all(q.info, c1, q.frames) == enc, "seed %d: output depends on thread count", 1000 + i);
  }
  // The generator must exercise every tile mode, or the round trip proves less than it claims.
  for (int m = 0; m < 6; m++) CHECK(modes[m] > 0, "tile mode %d never exercised", m);
  std::printf("roundtrip: %d sequences ok (tiles skip=%llu move=%llu solid=%llu pal=%llu intra=%llu inter=%llu)\n", n,
              (unsigned long long)modes[0], (unsigned long long)modes[1], (unsigned long long)modes[2],
              (unsigned long long)modes[3], (unsigned long long)modes[4], (unsigned long long)modes[5]);
}

void test_edge_cases() {
  // 1x1, all-identical, max-colour tiles, alpha extremes.
  for (uint32_t ch : {3u, 4u}) {
    wsc::StreamInfo s;
    s.width = 1;
    s.height = 1;
    s.channels = ch;
    std::vector<std::vector<uint8_t>> fr(5, std::vector<uint8_t>(ch, 7));
    fr[2][0] = 255;
    auto e = wsc::encode_all(s, {}, fr);
    std::vector<std::vector<uint8_t>> d;
    std::string err;
    CHECK(wsc::decode_all(e.data(), e.size(), d, err) && d == fr, "1x1 ch%u: %s", ch, err.c_str());
  }
  {
    wsc::StreamInfo s;
    s.width = 64;
    s.height = 64;
    std::vector<uint8_t> f(64 * 64 * 3);
    for (size_t i = 0; i < f.size(); i++) f[i] = uint8_t(i * 7 + i / 192);  // >254 colours per tile
    std::vector<std::vector<uint8_t>> fr(3, f);
    auto e = wsc::encode_all(s, {}, fr);
    std::vector<std::vector<uint8_t>> d;
    std::string err;
    CHECK(wsc::decode_all(e.data(), e.size(), d, err) && d == fr, "many colours: %s", err.c_str());
  }
  {  // invalid parameters are rejected
    wsc::StreamInfo s;
    s.width = 0;
    bool threw = false;
    try {
      wsc::Encoder e(s, {});
    } catch (const std::exception&) {
      threw = true;
    }
    CHECK(threw, "zero width accepted");
  }
  std::printf("edge cases ok\n");
}

void test_seek_index() {
  Seq q = make_seq(77, true);
  q.info.keyint = 3;
  while (q.frames.size() < 10) q.frames.push_back(q.frames.back());
  auto e = wsc::encode_all(q.info, q.cfg, q.frames);
  std::vector<uint64_t> off;
  std::vector<uint8_t> key;
  std::string err;
  CHECK(wsc::read_index(e.data(), e.size(), off, key, err), "%s", err.c_str());
  CHECK(off.size() == q.frames.size(), "index size");
  // Seek: decode from the keyframe at or before frame 7.
  size_t target = 7, k = target;
  while (!key[k]) k--;
  CHECK(k == 6, "keyframe position %zu", k);
  wsc::Decoder d;
  CHECK(d.open(e.data(), e.size()), "open");
  std::vector<uint8_t> out(q.frames[0].size());
  for (size_t i = k; i <= target; i++) {
    size_t end = i + 1 < off.size() ? off[i + 1] : e.size() - 16;  // next record (or index)
    if (i + 1 == off.size()) {
      uint32_t pl;
      bool kf;
      d.frame_header(e.data() + off[i], e.size() - off[i], pl, kf);
      end = off[i] + wsc::Decoder::kFrameHeaderSize + pl;
    }
    CHECK(d.decode(e.data() + off[i], end - off[i], out.data()), "seek decode %zu: %s", i, d.error().c_str());
  }
  CHECK(out == q.frames[target], "seek result mismatch");
  // Inter frame without reference must fail cleanly.
  wsc::Decoder d2;
  d2.open(e.data(), e.size());
  CHECK(!d2.decode(e.data() + off[7], off[8] - off[7], out.data()), "inter frame decoded without reference");
  std::printf("seek/index ok\n");
}

void test_corruption(int scale) {
  int truncs = 0, flips = 0;
  for (int i = 0; i < 20 * scale; i++) {
    Seq q = make_seq(5000 + uint64_t(i));
    auto e = wsc::encode_all(q.info, q.cfg, q.frames);
    Rng r{uint64_t(i)};
    // Truncation: every cut must fail cleanly; frames decoded before the cut must be correct.
    size_t step = std::max<size_t>(1, e.size() / 60);
    for (size_t cut = 0; cut < e.size(); cut += step + r.below(3)) {
      std::vector<std::vector<uint8_t>> d;
      std::string err;
      bool ok = wsc::decode_all(e.data(), cut, d, err);
      CHECK(!ok, "seed %d: truncated stream (%zu/%zu) accepted", i, cut, e.size());
      for (size_t k = 0; k + 1 < d.size(); k++) CHECK(d[k] == q.frames[k], "seed %d: bad prefix frame", i);
      truncs++;
    }
    // Single-bit flips: either rejected, or (header metadata) accepted with identical pixels.
    for (int k = 0; k < 40; k++) {
      std::vector<uint8_t> c = e;
      c[r.below(uint32_t(c.size()))] ^= uint8_t(1u << r.below(8));
      std::vector<std::vector<uint8_t>> d;
      std::string err;
      bool ok = wsc::decode_all(c.data(), c.size(), d, err);
      CHECK(!ok || d == q.frames, "seed %d: corrupted stream decoded to wrong pixels", i);
      flips++;
    }
  }
  std::printf("corruption: %d truncations, %d bit flips handled\n", truncs, flips);
}

// Mutation fuzz with valid CRCs, so the payload parser (tables, slices, modes, vectors, palettes,
// rANS) sees hostile data rather than being stopped by the checksum.
uint32_t crc32_ref(const uint8_t* d, size_t n) {
  uint32_t c = 0xffffffffu;
  for (size_t i = 0; i < n; i++) {
    c ^= d[i];
    for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
  }
  return c ^ 0xffffffffu;
}
void fix_crcs(std::vector<uint8_t>& c) {
  size_t pos = wsc::Decoder::kHeaderSize;
  while (pos + wsc::Decoder::kFrameHeaderSize <= c.size() && !std::memcmp(&c[pos], "WSCF", 4)) {
    uint32_t pl = uint32_t(c[pos + 4] | c[pos + 5] << 8 | c[pos + 6] << 16 | uint32_t(c[pos + 7]) << 24);
    if (pl > c.size() - pos - wsc::Decoder::kFrameHeaderSize) break;
    uint32_t crc = crc32_ref(&c[pos + 20], pl);
    for (int k = 0; k < 4; k++) c[pos + 16 + size_t(k)] = uint8_t(crc >> (8 * k));
    pos += wsc::Decoder::kFrameHeaderSize + pl;
  }
}
void test_fuzz(int scale) {
  int n = 0, accepted = 0;
  for (int i = 0; i < 40 * scale; i++) {
    Seq q = make_seq(9000 + uint64_t(i));
    auto e = wsc::encode_all(q.info, q.cfg, q.frames);
    Rng r{uint64_t(i) * 31 + 7};
    for (int k = 0; k < 100; k++) {
      std::vector<uint8_t> c = e;
      int muts = r.range(1, 8);
      for (int m = 0; m < muts; m++) {
        size_t at = wsc::Decoder::kHeaderSize + r.below(uint32_t(c.size() - wsc::Decoder::kHeaderSize));
        switch (r.below(4)) {
          case 0: c[at] ^= uint8_t(1u << r.below(8)); break;
          case 1: c[at] = uint8_t(r.next()); break;
          case 2: c[at] = r.below(2) ? 0 : 255; break;
          default: c.insert(c.begin() + long(at), uint8_t(r.next())); break;
        }
      }
      fix_crcs(c);
      std::vector<std::vector<uint8_t>> d;
      std::string err;
      accepted += wsc::decode_all(c.data(), c.size(), d, err, uint32_t(1 + k % 2));
      n++;
    }
  }
  std::printf("fuzz: %d mutated streams (CRC fixed), %d decoded without error, no crashes\n", n, accepted);
}

}  // namespace

int main(int argc, char** argv) {
  int scale = argc > 1 ? std::max(1, std::atoi(argv[1])) : 1;
  test_edge_cases();
  test_roundtrip(scale);
  test_seek_index();
  test_corruption(scale);
  test_fuzz(scale);
  std::printf(g_fail ? "FAILED (%d)\n" : "ALL PASSED\n", g_fail);
  return g_fail ? 1 : 0;
}
