// WSC reference encoder/decoder. Format: see research/wsc/DESIGN.md.
#include "wsc/wsc.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstring>
#include <map>
#include <stdexcept>
#include <thread>
#include <utility>

namespace wsc {
namespace {

struct Fail {
  const char* msg;
};
[[noreturn]] void fail(const char* m) { throw Fail{m}; }

// ---------------------------------------------------------------- byte helpers
void put8(std::vector<uint8_t>& o, uint32_t v) { o.push_back(uint8_t(v)); }
void put16(std::vector<uint8_t>& o, uint32_t v) {
  o.push_back(uint8_t(v));
  o.push_back(uint8_t(v >> 8));
}
void put32(std::vector<uint8_t>& o, uint32_t v) {
  put16(o, v & 0xffff);
  put16(o, v >> 16);
}
void put64(std::vector<uint8_t>& o, uint64_t v) {
  put32(o, uint32_t(v));
  put32(o, uint32_t(v >> 32));
}
void putv(std::vector<uint8_t>& o, uint32_t v) {
  while (v >= 128) {
    o.push_back(uint8_t(v | 128));
    v >>= 7;
  }
  o.push_back(uint8_t(v));
}
uint16_t rd16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
uint32_t rd32(const uint8_t* p) { return uint32_t(rd16(p)) | uint32_t(rd16(p + 2)) << 16; }
uint64_t rd64(const uint8_t* p) { return uint64_t(rd32(p)) | uint64_t(rd32(p + 4)) << 32; }

struct Reader {
  const uint8_t* p;
  const uint8_t* e;
  size_t left() const { return size_t(e - p); }
  const uint8_t* take(size_t n) {
    if (left() < n) fail("truncated payload");
    const uint8_t* r = p;
    p += n;
    return r;
  }
  uint8_t u8() { return *take(1); }
  uint16_t u16() { return rd16(take(2)); }
  uint32_t u32() { return rd32(take(4)); }
  uint32_t var() {
    uint32_t v = 0;
    for (int s = 0; s <= 28; s += 7) {
      uint8_t b = u8();
      v |= uint32_t(b & 127) << s;
      if (!(b & 128)) return v;
    }
    fail("bad varint");
  }
};

uint32_t crc32(const uint8_t* d, size_t n) {
  static const auto table = [] {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      t[i] = c;
    }
    return t;
  }();
  uint32_t c = 0xffffffffu;
  for (size_t i = 0; i < n; i++) c = table[(c ^ d[i]) & 255] ^ (c >> 8);
  return c ^ 0xffffffffu;
}

constexpr uint8_t kFileMagic[4] = {'W', 'S', 'C', 'S'};
constexpr uint8_t kFrameMagic[4] = {'W', 'S', 'C', 'F'};
constexpr uint8_t kIndexMagic[4] = {'W', 'S', 'C', 'I'};
constexpr uint8_t kEndMagic[4] = {'W', 'S', 'C', 'E'};

// ---------------------------------------------------------------- contexts
enum : int {
  C_MODE = 0,    // 6: by previous tile's mode
  C_MV = 6,      // 1: vector index
  C_SOLID = 7,   // 4: per channel
  C_PALN = 11,   // 1: palette size - 2
  C_PALC = 12,   // 4: palette colour bytes per channel
  C_PIDX = 16,   // 4: palette index symbols
  C_INTRA = 20,  // 48: MED residuals (plane bases below)
  C_INTER = 68,  // 48: residuals against the reference frame
  NCTX = 116
};
constexpr int kPlaneBase[4] = {0, 8, 24, 40};
enum Mode : int { SKIP, MOVE, SOLID, PAL, INTRA, INTER, NMODES };
constexpr int kMaxPalette = 254;

inline int bucket(int g) {
  return g == 0 ? 0 : g < 3 ? 1 : g < 6 ? 2 : g < 12 ? 3 : g < 24 ? 4 : g < 48 ? 5 : g < 96 ? 6 : 7;
}
inline int zz(int diff) {  // diff mod 256 -> zigzag of its int8 value
  int s = int(int8_t(uint8_t(diff)));
  return s >= 0 ? 2 * s : -2 * s - 1;
}
inline int unzz(int z) { return (z & 1) ? -((z + 1) >> 1) : (z >> 1); }

// ---------------------------------------------------------------- rANS (byte-wise, 32-bit state)
constexpr uint32_t kProbBits = 12, kProbScale = 1u << kProbBits, kRansL = 1u << 23;

struct Table {
  uint16_t freq[256];
  uint16_t cum[256];
  bool present = false;
};

void build_table(const uint32_t* cnt, Table& t) {
  uint64_t total = 0;
  int best = -1;
  for (int i = 0; i < 256; i++) {
    total += cnt[i];
    if (cnt[i] && (best < 0 || cnt[i] > cnt[best])) best = i;
  }
  t.present = total > 0;
  if (!t.present) return;
  // Proportional with a floor of 1; the sum is then fixed up on the most frequent symbol, or, if
  // the floors overshoot, taken from the largest entries (one sorted pass, not a scan per unit).
  int f[256], sum = 0;
  for (int i = 0; i < 256; i++) {
    f[i] = cnt[i] ? int(std::max<uint64_t>(1, uint64_t(cnt[i]) * kProbScale / total)) : 0;
    sum += f[i];
  }
  if (sum < int(kProbScale)) f[best] += int(kProbScale) - sum;
  if (sum > int(kProbScale)) {
    int order[256];
    for (int i = 0; i < 256; i++) order[i] = i;
    std::sort(order, order + 256, [&](int a, int b) { return f[a] != f[b] ? f[a] > f[b] : a < b; });
    int excess = sum - int(kProbScale);
    while (excess > 0)  // round-robin over symbols with f > 1, largest first
      for (int k = 0; k < 256 && excess > 0 && f[order[k]] > 1; k++) {
        int take = std::min(excess, std::max(1, (f[order[k]] - 1) / 8));
        f[order[k]] -= take;
        excess -= take;
      }
  }
  uint32_t c = 0;
  for (int i = 0; i < 256; i++) {
    t.freq[i] = uint16_t(f[i]);
    t.cum[i] = uint16_t(c);
    c += uint32_t(f[i]);
  }
}

void write_table(std::vector<uint8_t>& o, const Table& t) {
  int syms[256], n = 0;
  for (int i = 0; i < 256; i++)
    if (t.freq[i]) syms[n++] = i;
  put8(o, uint32_t(n - 1));
  if (n == 1) {
    put8(o, uint32_t(syms[0]));
    return;
  }
  if (n <= 32) {
    for (int k = 0; k < n; k++) put8(o, uint32_t(syms[k]));
  } else {
    uint8_t bm[32] = {};
    for (int k = 0; k < n; k++) bm[syms[k] >> 3] |= uint8_t(1u << (syms[k] & 7));
    o.insert(o.end(), bm, bm + 32);
  }
  for (int k = 0; k < n - 1; k++) putv(o, t.freq[syms[k]]);
}

// Decoder table: 4096-entry LUT, entry = sym | (freq-1) << 8 | cum << 20.
void read_table(Reader& r, std::vector<uint32_t>& lut) {
  int n = r.u8() + 1;
  int syms[256];
  if (n == 1) {
    syms[0] = r.u8();
  } else if (n <= 32) {
    for (int k = 0; k < n; k++) {
      syms[k] = r.u8();
      if (k && syms[k] <= syms[k - 1]) fail("table symbols not ascending");
    }
  } else {
    const uint8_t* bm = r.take(32);
    int k = 0;
    for (int i = 0; i < 256; i++)
      if (bm[i >> 3] >> (i & 7) & 1) {
        if (k == n) fail("table bitmap count mismatch");
        syms[k++] = i;
      }
    if (k != n) fail("table bitmap count mismatch");
  }
  uint32_t freq[256], sum = 0;
  for (int k = 0; k < n - 1; k++) {
    uint32_t f = r.var();
    if (f == 0 || f >= kProbScale) fail("bad table frequency");
    sum += f;
    if (sum >= kProbScale) fail("table frequencies overflow");
    freq[k] = f;
  }
  freq[n - 1] = kProbScale - sum;
  lut.resize(kProbScale);
  uint32_t c = 0;
  for (int k = 0; k < n; k++) {
    uint32_t e = uint32_t(syms[k]) | (freq[k] - 1) << 8 | c << 20;
    for (uint32_t j = 0; j < freq[k]; j++) lut[c + j] = e;
    c += freq[k];
  }
}

void table_to_lut(const Table& t, std::vector<uint32_t>& lut) {
  lut.resize(kProbScale);
  for (uint32_t v = 0; v < 256; v++)
    for (uint32_t j = 0; j < t.freq[v]; j++) lut[t.cum[v] + j] = v | (uint32_t(t.freq[v]) - 1) << 8 | uint32_t(t.cum[v]) << 20;
}

// Backward adaptation: per-context symbol history (decayed by 1/4 in every frame the context is
// used). The default table for a frame is built from the history of earlier frames, which the
// decoder has too, so it costs nothing to transmit. Seen symbols never decay to zero.
// Adaptive table: history counts, plus a floor for every symbol once the context has any history,
// so a symbol never seen before does not force an explicit table.
void build_adaptive(const uint32_t* acc, Table& t) {
  uint32_t c[256];
  bool any = false;
  for (int v = 0; v < 256; v++) any |= acc[v] != 0;
  for (int v = 0; v < 256; v++) c[v] = any ? acc[v] * 4 + 1 : 0;
  build_table(c, t);
}

void history_add(uint32_t* acc, const uint32_t* h) {
  bool any = false;
  for (int v = 0; v < 256; v++) any |= h[v] != 0;
  if (!any) return;
  for (int v = 0; v < 256; v++) acc[v] = acc[v] - (acc[v] >> 2) + h[v];
}

void rans_encode(const std::vector<uint16_t>& syms, const Table* tabs, std::vector<uint8_t>& out) {
  std::vector<uint8_t> buf;
  buf.reserve(syms.size() / 4 + 16);
  uint32_t x = kRansL;
  for (size_t i = syms.size(); i-- > 0;) {
    const Table& t = tabs[syms[i] >> 8];
    uint32_t s = syms[i] & 255, f = t.freq[s];
    uint32_t xmax = ((kRansL >> kProbBits) << 8) * f;
    while (x >= xmax) {
      buf.push_back(uint8_t(x));
      x >>= 8;
    }
    x = ((x / f) << kProbBits) + (x % f) + t.cum[s];
  }
  if (buf.empty() && x == kRansL) {  // zero-entropy stream (e.g. an all-skip slice): no bytes at all
    out.clear();
    return;
  }
  buf.push_back(uint8_t(x >> 24));
  buf.push_back(uint8_t(x >> 16));
  buf.push_back(uint8_t(x >> 8));
  buf.push_back(uint8_t(x));
  out.assign(buf.rbegin(), buf.rend());
}

struct DecIO {
  uint32_t x = 0;
  const uint8_t* p = nullptr;
  const uint8_t* e = nullptr;
  const std::vector<uint32_t>* luts = nullptr;
  uint32_t* hist = nullptr;  // decoded symbol counts (ctx*256+sym), feeds the table history
  void init(const uint8_t* b, size_t n, const std::vector<uint32_t>* l, uint32_t* h) {
    hist = h;
    if (n == 0) {  // empty stream == initial state, every symbol must have probability 1
      x = kRansL;
      p = e = b;
      luts = l;
      return;
    }
    if (n < 4) fail("rANS stream too short");
    x = rd32(b);
    if (x < kRansL || x >= (1u << 31)) fail("bad rANS initial state");
    p = b + 4;
    e = b + n;
    luts = l;
  }
  int get(int ctx) {
    const std::vector<uint32_t>& lut = luts[ctx];
    if (lut.empty()) fail("symbol in context without table");
    uint32_t v = lut[x & (kProbScale - 1)];
    uint32_t f = ((v >> 8) & 4095) + 1, c = v >> 20;
    x = f * (x >> kProbBits) + (x & (kProbScale - 1)) - c;
    while (x < kRansL) {
      if (p >= e) fail("rANS stream exhausted");
      x = (x << 8) | *p++;
    }
    hist[size_t(ctx) * 256 + (v & 255)]++;
    return int(v & 255);
  }
  void finish() const {
    if (x != kRansL || p != e) fail("rANS stream did not end cleanly");
  }
};

struct EncIO {
  std::vector<uint16_t>* v;
  void put(int ctx, int sym) { v->push_back(uint16_t(ctx << 8 | sym)); }
};

// ---------------------------------------------------------------- geometry & tiles
struct Geo {
  uint32_t W, H, C, T, TW, TH;
};
Geo make_geo(const StreamInfo& s) {
  uint32_t T = 1u << s.tile_log2;
  return {s.width, s.height, s.channels, T, (s.width + T - 1) / T, (s.height + T - 1) / T};
}
struct Vec {
  int dx, dy;
};

bool valid_info(const StreamInfo& s) {
  return s.width >= 1 && s.height >= 1 && s.width <= kMaxDim && s.height <= kMaxDim &&
         uint64_t(s.width) * s.height <= kMaxPixels && (s.channels == 3 || s.channels == 4) &&
         (s.tile_log2 >= 4 && s.tile_log2 <= 6) && s.fps_num && s.fps_den;
}

bool ref_in_bounds(const Geo& g, int x0, int y0, int tw, int th, Vec v) {
  int64_t rx = int64_t(x0) + v.dx, ry = int64_t(y0) + v.dy;
  return rx >= 0 && ry >= 0 && rx + tw <= int64_t(g.W) && ry + th <= int64_t(g.H);
}

// Reversible colour transform (lossless, mod 256): Y=G, U=R-G+128, V=B-G+128, A=A.
void load_planes(const Geo& g, const uint8_t* f, int x0, int y0, int tw, int th, uint8_t* const* pl) {
  const int C = int(g.C);
  for (int y = 0; y < th; y++) {
    const uint8_t* q = f + (size_t(y0 + y) * g.W + size_t(x0)) * size_t(C);
    for (int x = 0; x < tw; x++, q += C) {
      int i = y * tw + x;
      uint8_t gr = q[1];
      pl[0][i] = gr;
      pl[1][i] = uint8_t(q[0] - gr + 128);
      pl[2][i] = uint8_t(q[2] - gr + 128);
      if (C == 4) pl[3][i] = q[3];
    }
  }
}
void store_planes(const Geo& g, uint8_t* f, int x0, int y0, int tw, int th, uint8_t* const* pl) {
  const int C = int(g.C);
  for (int y = 0; y < th; y++) {
    uint8_t* q = f + (size_t(y0 + y) * g.W + size_t(x0)) * size_t(C);
    for (int x = 0; x < tw; x++, q += C) {
      int i = y * tw + x;
      uint8_t gr = pl[0][i];
      q[0] = uint8_t(pl[1][i] + gr - 128);
      q[1] = gr;
      q[2] = uint8_t(pl[2][i] + gr - 128);
      if (C == 4) q[3] = pl[3][i];
    }
  }
}
void copy_block(const Geo& g, uint8_t* dst, const uint8_t* src, int x0, int y0, int tw, int th, Vec v) {
  const size_t C = g.C;
  for (int y = 0; y < th; y++)
    std::memcpy(dst + (size_t(y0 + y) * g.W + size_t(x0)) * C,
                src + (size_t(y0 + y + v.dy) * g.W + size_t(x0 + v.dx)) * C, size_t(tw) * C);
}
bool block_eq(const Geo& g, const uint8_t* a, const uint8_t* b, int x0, int y0, int tw, int th, Vec v) {
  const size_t C = g.C;
  for (int y = 0; y < th; y++)
    if (std::memcmp(a + (size_t(y0 + y) * g.W + size_t(x0)) * C,
                    b + (size_t(y0 + y + v.dy) * g.W + size_t(x0 + v.dx)) * C, size_t(tw) * C))
      return false;
  return true;
}

// Shared encode/decode kernels: DEC=false reads planes and emits symbols, DEC=true decodes into planes.
template <bool DEC, class IO>
void intra_tile(IO& io, uint8_t* const* pl, int tw, int th, int C) {
  static constexpr int dflt[4] = {0, 128, 128, 255};
  for (int y = 0; y < th; y++)
    for (int x = 0; x < tw; x++) {
      int i = y * tw + x, flag = 0;
      for (int p = 0; p < C; p++) {
        uint8_t* P = pl[p];
        int a, b, c;
        if (x > 0 && y > 0) {
          a = P[i - 1];
          b = P[i - tw];
          c = P[i - tw - 1];
        } else if (x > 0) {
          a = b = c = P[i - 1];
        } else if (y > 0) {
          a = b = c = P[i - tw];
        } else {
          a = b = c = dflt[p];
        }
        int mx = std::max(a, b), mn = std::min(a, b);
        int pred = c >= mx ? mn : c <= mn ? mx : a + b - c;
        int d = (y > 0 && x + 1 < tw) ? P[i - tw + 1] : b;
        int ctx = C_INTRA + kPlaneBase[p] + bucket(std::abs(a - c) + std::abs(b - c) + std::abs(d - b)) +
                  ((p == 1 || p == 2) && flag ? 8 : 0);
        int sym;
        if constexpr (DEC) {
          sym = io.get(ctx);
          P[i] = uint8_t(pred + unzz(sym));
        } else {
          sym = zz(P[i] - pred);
          io.put(ctx, sym);
        }
        flag |= sym;
      }
    }
}

// MIX: per-pixel causal switching between predictors {ref(v), ref(0) (if v != 0), MED(current)}.
// For each pixel, the predictor with the smallest error at the left+up neighbours (all planes) is used;
// the decoder makes the same choice from decoded pixels, so no per-pixel side info is sent. This
// handles tiles straddling a moving and a static region, a window edge over wallpaper, and newly
// exposed content, without splitting tiles. err holds |residual| per candidate/plane, clamped to 255.
template <bool DEC, class IO>
void mix_tile(IO& io, uint8_t* const* pl, uint8_t* const* rv, uint8_t* const* r0, uint8_t* err, int tw, int th,
              int C) {
  static constexpr int dflt[4] = {0, 128, 128, 255};
  const int K = r0 ? 3 : 2;  // candidate 0 = ref(v), 1 = ref(0) or MED, 2 = MED
  const size_t N = size_t(tw) * size_t(th);
  auto E = [&](int k, int p) { return err + (size_t(k) * 4 + size_t(p)) * N; };
  for (int y = 0; y < th; y++)
    for (int x = 0; x < tw; x++) {
      const int i = y * tw + x;
      int best = 0, bs = INT32_MAX;
      for (int k = 0; k < K; k++) {
        int sc = 0;
        for (int p = 0; p < C; p++) {
          const uint8_t* e = E(k, p);
          sc += (x > 0 ? e[i - 1] : 0) + (y > 0 ? e[i - tw] : 0);
        }
        if (sc < bs) {
          bs = sc;
          best = k;
        }
      }
      int flag = 0;
      for (int p = 0; p < C; p++) {
        uint8_t* P = pl[p];
        int a, b, c;
        if (x > 0 && y > 0) {
          a = P[i - 1];
          b = P[i - tw];
          c = P[i - tw - 1];
        } else if (x > 0) {
          a = b = c = P[i - 1];
        } else if (y > 0) {
          a = b = c = P[i - tw];
        } else {
          a = b = c = dflt[p];
        }
        int mx = std::max(a, b), mn = std::min(a, b);
        int med = c >= mx ? mn : c <= mn ? mx : a + b - c;
        int pr[3] = {rv[p][i], K == 3 ? r0[p][i] : med, med};
        const uint8_t* eb = E(best, p);
        int ce = (x > 0 ? eb[i - 1] : 0) + (y > 0 ? eb[i - tw] : 0);
        int ctx = C_INTER + kPlaneBase[p] + bucket(ce) + ((p == 1 || p == 2) && flag ? 8 : 0);
        int sym;
        if constexpr (DEC) {
          sym = io.get(ctx);
          P[i] = uint8_t(pr[best] + unzz(sym));
        } else {
          sym = zz(P[i] - pr[best]);
          io.put(ctx, sym);
        }
        for (int k = 0; k < K; k++) E(k, p)[i] = uint8_t(zz(P[i] - pr[k]));
        flag |= sym;
      }
    }
}

template <bool DEC, class IO>
void pal_tile(IO& io, uint8_t* idx, int tw, int th, int n) {
  for (int y = 0; y < th; y++)
    for (int x = 0; x < tw; x++) {
      int i = y * tw + x;
      int L = x > 0 ? idx[i - 1] : -1, U = y > 0 ? idx[i - tw] : -1;
      int ctx = (x == 0 || y == 0) ? 3 : L != U ? 0 : (x + 1 < tw && idx[i - tw + 1] == U) ? 1 : 2;
      if constexpr (DEC) {
        int s = io.get(C_PIDX + ctx), v;
        if (s == 0) {
          if (L < 0) fail("palette: copy-left at column 0");
          v = L;
        } else if (s == 1) {
          if (U < 0) fail("palette: copy-up at row 0");
          v = U;
        } else {
          v = s - 2;
          if (v >= n) fail("palette index out of range");
        }
        idx[i] = uint8_t(v);
      } else {
        int v = idx[i];
        io.put(C_PIDX + ctx, v == L ? 0 : v == U ? 1 : 2 + v);
      }
    }
}

// Persistent worker pool (spawning threads per frame cost more than the work at 1080p).
// run(n, f) calls f(0..n-1) with dynamic scheduling; the calling thread participates.
class Pool {
 public:
  explicit Pool(uint32_t n) {
    for (uint32_t i = 1; i < n; i++) th_.emplace_back([this] { loop(); });
  }
  ~Pool() {
    {
      std::lock_guard<std::mutex> l(m_);
      stop_ = true;
    }
    cv_.notify_all();
    for (auto& t : th_) t.join();
  }
  uint32_t size() const { return uint32_t(th_.size()) + 1; }
  void run(uint32_t n, const std::function<void(uint32_t)>& f) {
    if (th_.empty() || n <= 1) {
      for (uint32_t i = 0; i < n; i++) f(i);
      return;
    }
    {
      std::lock_guard<std::mutex> l(m_);
      job_ = &f;
      n_ = n;
      next_ = 0;
      active_ = th_.size();
      gen_++;
    }
    cv_.notify_all();
    work();
    std::unique_lock<std::mutex> l(m_);
    done_.wait(l, [&] { return active_ == 0; });
    job_ = nullptr;
  }

 private:
  void work() {
    for (uint32_t i; (i = next_.fetch_add(1)) < n_;) (*job_)(i);
  }
  void loop() {
    uint64_t seen = 0;
    for (;;) {
      {
        std::unique_lock<std::mutex> l(m_);
        cv_.wait(l, [&] { return stop_ || gen_ != seen; });
        if (stop_) return;
        seen = gen_;
      }
      work();
      std::lock_guard<std::mutex> l(m_);
      if (--active_ == 0) done_.notify_one();
    }
  }
  std::vector<std::thread> th_;
  std::mutex m_;
  std::condition_variable cv_, done_;
  const std::function<void(uint32_t)>* job_ = nullptr;
  std::atomic<uint32_t> next_{0};
  uint32_t n_ = 0;
  size_t active_ = 0;
  uint64_t gen_ = 0;
  bool stop_ = false;
};

uint32_t slice_row(uint32_t s, uint32_t ns, uint32_t TH) { return uint32_t(uint64_t(s) * TH / ns); }

// Integer log2 in 1/256 bit (linear mantissa interpolation; deterministic on every platform).
inline int64_t lg256(uint32_t n) {
  if (n <= 1) return 0;
  int msb = 31 - __builtin_clz(n);
  uint32_t frac = msb >= 8 ? (n >> (msb - 8)) - 256 : (n << (8 - msb)) - 256;
  return int64_t(msb) * 256 + frac;
}
// Empirical order-0 cost (1/256 bit) of a symbol histogram: N lg N - sum n lg n.
int64_t hist_cost(const uint32_t* h, uint32_t n) {
  int64_t c = int64_t(n) * lg256(n);
  for (int i = 0; i < 256; i++)
    if (h[i]) c -= int64_t(h[i]) * lg256(h[i]);
  return c;
}
// Cost estimate of a candidate symbol buffer: per-plane (low byte of ctx group) order-0 histograms.
int64_t est_cost(const std::vector<uint16_t>& v, int nplanes) {
  uint32_t h[4][256] = {};
  uint32_t n[4] = {};
  for (size_t i = 0; i < v.size(); i++) {
    int p = nplanes > 1 ? int(i % size_t(nplanes)) : 0;
    h[p][v[i] & 255]++;
    n[p]++;
  }
  int64_t c = 0;
  for (int p = 0; p < std::max(1, nplanes); p++) c += hist_cost(h[p], n[p]);
  return c;
}

}  // namespace

// ================================================================ encoder
struct Encoder::Impl {
  StreamInfo info;
  EncoderConfig cfg;
  Geo g{};
  std::vector<uint8_t> prev;
  bool have_prev = false;
  uint32_t frame_no = 0, since_key = 0;
  uint64_t pos = Decoder::kHeaderSize;
  std::vector<uint64_t> index;
  std::vector<uint8_t> changed;
  std::vector<std::array<int16_t, 2>> hits;
  std::vector<Vec> vecs;
  std::vector<uint32_t> acc = std::vector<uint32_t>(size_t(NCTX) * 256);  // table history
  std::unique_ptr<Pool> pool;
  struct Slice {
    std::vector<uint16_t> syms;
    std::vector<uint32_t> hist;
    std::vector<uint8_t> out;
    uint32_t modes[NMODES] = {};
  };
  std::vector<Slice> slices;

  void search(const uint8_t* cur);
  void model_slice(const uint8_t* cur, bool key, uint32_t s, uint32_t ns);
};

Encoder::Encoder(const StreamInfo& info, const EncoderConfig& cfg) : p_(new Impl) {
  p_->info = info;
  p_->cfg = cfg;
  if (!valid_info(info)) {
    delete p_;
    throw std::invalid_argument("wsc: invalid stream parameters");
  }
  p_->cfg.slices = std::clamp(cfg.slices, 1u, 255u);
  p_->cfg.threads = std::clamp(cfg.threads, 1u, 256u);
  p_->cfg.palette_max = std::clamp(cfg.palette_max, 2u, uint32_t(kMaxPalette));
  p_->g = make_geo(info);
  p_->pool = std::make_unique<Pool>(p_->cfg.threads);
}
Encoder::~Encoder() { delete p_; }

std::vector<uint8_t> Encoder::header() const {
  const StreamInfo& s = p_->info;
  std::vector<uint8_t> o(kFileMagic, kFileMagic + 4);
  put16(o, kVersion);
  put16(o, Decoder::kHeaderSize);
  put32(o, s.width);
  put32(o, s.height);
  put8(o, s.channels);
  put8(o, s.tile_log2);
  put16(o, 0);  // flags (reserved, must be 0)
  put32(o, s.fps_num);
  put32(o, s.fps_den);
  put32(o, s.keyint);
  return o;
}

// Hash-based block matching: index 32-pixel horizontal segments of the previous frame on every 8th
// row, then look up segments of changed tiles. Finds scroll and window-drag translations of any size.
void Encoder::Impl::search(const uint8_t* cur) {
  // Content-defined anchors: a 32-px window is an anchor if its hash falls in a 1/8 class. The previous
  // frame indexes anchors on every 8th row; a changed tile scans all window starts in its first 8 rows,
  // so content that moved by any (dx, dy) hits the same anchors. ~1/64 of positions are inserted.
  constexpr int L = 32, S = 8;
  const uint64_t B = 0x100000001B3ull;
  const Geo& G = g;
  vecs.assign(1, Vec{0, 0});
  std::fill(hits.begin(), hits.end(), std::array<int16_t, 2>{-1, -1});
  uint32_t nchanged = 0;
  for (uint8_t c : changed) nchanged += c;
  // Heuristic (encoder-only): a few changed tiles are usually cursor/caret; zero-vector MIX covers it.
  if (!cfg.motion_search || nchanged < 4 || G.W < uint32_t(L)) return;
  auto pix = [&](const uint8_t* f, size_t x, size_t y) {
    const uint8_t* q = f + (y * G.W + x) * G.C;
    uint32_t v = uint32_t(q[0]) | uint32_t(q[1]) << 8 | uint32_t(q[2]) << 16;
    return G.C == 4 ? v | uint32_t(q[3]) << 24 : v;
  };
  auto anchor = [](uint64_t h) { return ((h * 0xD6E8FEB86659FD93ull) >> 61) == 0; };
  auto flat = [&](const uint8_t* f, uint32_t x, uint32_t y) {
    uint32_t p0 = pix(f, x, y);
    for (int i = 1; i < L; i++)
      if (pix(f, x + uint32_t(i), y) != p0) return false;
    return true;
  };
  uint64_t BL = 1;
  for (int i = 0; i < L - 1; i++) BL *= B;
  size_t entries = size_t((G.H + S - 1) / S) * (G.W - L + 1) / 6 + 64, cap = 1;
  while (cap < entries * 2) cap <<= 1;
  std::vector<uint64_t> keys(cap, 0);
  std::vector<uint32_t> where(cap);
  size_t used = 0;
  auto slot = [&](uint64_t h) { return size_t((h * 0x9E3779B97F4A7C15ull) >> 20) & (cap - 1); };
  // Anchor extraction is row-parallel; insertion is serial in row order (deterministic, first wins).
  const uint32_t nrows = (G.H + S - 1) / S;
  std::vector<std::vector<std::pair<uint64_t, uint32_t>>> rows(nrows);
  pool->run(nrows, [&](uint32_t ri) {
    const uint32_t y = ri * S;
    uint64_t h = 0;
    for (uint32_t x = 0; x < G.W; x++) {
      uint32_t p = pix(prev.data(), x, y);
      h = x >= uint32_t(L) ? (h - uint64_t(pix(prev.data(), x - L, y)) * BL) * B + p : h * B + p;
      if (x + 1 < uint32_t(L) || !anchor(h) || flat(prev.data(), x + 1 - L, y)) continue;
      rows[ri].push_back({h | 1, (y << 16) | (x + 1 - L)});
    }
  });
  for (auto& row : rows)
    for (auto& [key, at] : row) {
      if (used * 2 >= cap) break;
      for (size_t k = slot(key);; k = (k + 1) & (cap - 1)) {
        if (keys[k] == key) break;  // keep first occurrence
        if (!keys[k]) {
          keys[k] = key;
          where[k] = at;
          used++;
          break;
        }
      }
    }
  std::map<std::pair<int, int>, uint32_t> votes;  // ordered => deterministic
  std::vector<std::array<Vec, 2>> raw(changed.size());
  std::vector<uint8_t> nraw(changed.size(), 0);
  for (uint32_t ty = 0; ty < G.TH; ty++)
    for (uint32_t tx = 0; tx < G.TW; tx++) {
      size_t t = size_t(ty) * G.TW + tx;
      uint32_t x0 = tx * G.T, y0 = ty * G.T;
      if (!changed[t] || x0 + L > G.W) continue;
      // Propagation: a scrolled/dragged region moves as one, so try the left/up tile's vector first.
      const int tw = std::min(int(G.T), int(G.W - x0)), th = std::min(int(G.T), int(G.H - y0));
      bool propagated = false;
      for (size_t nb : {tx ? t - 1 : t, ty ? t - G.TW : t}) {
        if (nb == t || !nraw[nb] || propagated) continue;
        Vec v = raw[nb][0];
        if (ref_in_bounds(G, int(x0), int(y0), tw, th, v) && block_eq(G, cur, prev.data(), int(x0), int(y0), tw, th, v)) {
          raw[t][nraw[t]++] = v;
          votes[{v.dy, v.dx}]++;
          propagated = true;
        }
      }
      if (propagated) continue;
      const uint32_t xend = std::min(x0 + G.T, G.W - L + 1);  // window starts [x0, xend)
      for (uint32_t r = 0; r < uint32_t(S) && y0 + r < G.H && nraw[t] < 2; r++) {
        const uint32_t y = y0 + r;
        uint64_t h = 0;
        for (int i = 0; i < L; i++) h = h * B + pix(cur, x0 + uint32_t(i), y);
        for (uint32_t x = x0; x < xend && nraw[t] < 2; x++) {
          if (x > x0) h = (h - uint64_t(pix(cur, x - 1, y)) * BL) * B + pix(cur, x - 1 + L, y);
          if (!anchor(h) || flat(cur, x, y)) continue;
          uint64_t key = h | 1;
          for (size_t k = slot(key); keys[k]; k = (k + 1) & (cap - 1)) {
            if (keys[k] != key) continue;
            Vec v{int(where[k] & 0xffff) - int(x), int(where[k] >> 16) - int(y)};
            bool dup = nraw[t] && raw[t][0].dx == v.dx && raw[t][0].dy == v.dy;
            if ((v.dx || v.dy) && !dup) {
              raw[t][nraw[t]++] = v;
              votes[{v.dy, v.dx}]++;
            }
            break;
          }
        }
      }
    }
  std::vector<std::pair<uint32_t, std::pair<int, int>>> order;
  for (auto& kv : votes) order.push_back({kv.second, kv.first});
  std::stable_sort(order.begin(), order.end(), [](auto& a, auto& b) { return a.first > b.first; });
  for (size_t i = 0; i < order.size() && vecs.size() < 255; i++)
    vecs.push_back(Vec{order[i].second.second, order[i].second.first});
  for (size_t t = 0; t < changed.size(); t++)
    for (int k = 0; k < nraw[t]; k++)
      for (size_t j = 1; j < vecs.size(); j++)
        if (vecs[j].dx == raw[t][k].dx && vecs[j].dy == raw[t][k].dy) hits[t][k] = int16_t(j);
}

void Encoder::Impl::model_slice(const uint8_t* cur, bool key, uint32_t s, uint32_t ns) {
  Slice& S = slices[s];
  S.syms.clear();
  S.hist.assign(size_t(NCTX) * 256, 0);
  std::fill(std::begin(S.modes), std::end(S.modes), 0u);
  const Geo& G = g;
  const int C = int(G.C), T = int(G.T);
  const uint32_t r0 = slice_row(s, ns, G.TH), r1 = slice_row(s + 1, ns, G.TH);
  std::vector<uint8_t> work(size_t(T) * T * 24);
  uint8_t *cp[4], *rp[4], *zp[4];
  uint8_t* err = work.data() + size_t(12) * T * T;
  for (int p = 0; p < 4; p++) {
    cp[p] = work.data() + size_t(p) * T * T;
    rp[p] = cp[p] + size_t(4) * T * T;
    zp[p] = rp[p] + size_t(4) * T * T;
  }
  std::vector<uint16_t> b_intra, b_inter, b_inter2, b_pal;
  std::vector<uint8_t> idx(size_t(T) * T);
  std::vector<int> upvec(G.TW, -1);
  // Palette colour counting: small open-addressing table (tile <= 4096 px).
  constexpr int HS = 1024;
  std::vector<uint32_t> hkey(HS), hcnt(HS);
  std::vector<int> hpos(HS);
  std::vector<uint8_t> hused(HS);
  std::vector<int> used_slots;
  std::vector<std::pair<uint32_t, uint32_t>> pal;  // (count, colour)
  int prevmode = SKIP;
  auto emit = [&](int ctx, int sym) {
    S.syms.push_back(uint16_t(ctx << 8 | sym));
    S.hist[size_t(ctx) * 256 + size_t(sym)]++;
  };
  auto emit_buf = [&](const std::vector<uint16_t>& b) {
    for (uint16_t v : b) {
      S.syms.push_back(v);
      S.hist[v]++;  // v = ctx*256 + sym
    }
  };
  for (uint32_t ty = r0; ty < r1; ty++) {
    int leftvec = -1;
    for (uint32_t tx = 0; tx < G.TW; tx++) {
      const size_t t = size_t(ty) * G.TW + tx;
      const int x0 = int(tx) * T, y0 = int(ty) * T;
      const int tw = std::min(T, int(G.W) - x0), th = std::min(T, int(G.H) - y0);
      int mode = -1, vi = -1;
      if (!key && !changed[t]) mode = SKIP;
      if (mode < 0 && !key) {  // exact translated copy
        int cand[8], nc = 0;
        for (int k = 0; k < 2; k++)
          if (hits[t][k] > 0) cand[nc++] = hits[t][k];
        if (leftvec > 0) cand[nc++] = leftvec;
        if (upvec[tx] > 0) cand[nc++] = upvec[tx];
        for (int j = 1; j < int(vecs.size()) && j <= 4 && nc < 8; j++) cand[nc++] = j;
        for (int k = 0; k < nc && mode < 0; k++) {
          bool seen = false;
          for (int m = 0; m < k; m++) seen |= cand[m] == cand[k];
          Vec v = vecs[size_t(cand[k])];
          if (!seen && ref_in_bounds(G, x0, y0, tw, th, v) &&
              block_eq(G, cur, prev.data(), x0, y0, tw, th, v)) {
            mode = MOVE;
            vi = cand[k];
          }
        }
      }
      int ncol = 0;
      if (mode < 0) {  // count colours (stop past palette_max)
        used_slots.clear();
        pal.clear();
        uint32_t lastc = 0;
        int lastslot = -1;
        for (int y = 0; y < th && ncol <= int(cfg.palette_max); y++) {
          const uint8_t* q = cur + (size_t(y0 + y) * G.W + size_t(x0)) * size_t(C);
          for (int x = 0; x < tw; x++, q += C) {
            uint32_t col = uint32_t(q[0]) | uint32_t(q[1]) << 8 | uint32_t(q[2]) << 16 |
                           (C == 4 ? uint32_t(q[3]) << 24 : 0u);
            if (lastslot >= 0 && col == lastc) {
              hcnt[size_t(lastslot)]++;
              continue;
            }
            size_t k = size_t((col * 0x9E3779B1u) >> 22) & (HS - 1);
            while (hused[k] && hkey[k] != col) k = (k + 1) & (HS - 1);
            if (!hused[k]) {
              hused[k] = 1;
              hkey[k] = col;
              hcnt[k] = 0;
              used_slots.push_back(int(k));
              ncol++;
            }
            hcnt[k]++;
            lastc = col;
            lastslot = int(k);
          }
        }
        if (ncol == 1) mode = SOLID;
      }
      int64_t best = INT64_MAX;
      if (mode < 0) {
        load_planes(G, cur, x0, y0, tw, th, cp);
        EncIO io{&b_intra};
        b_intra.clear();
        intra_tile<false>(io, cp, tw, th, C);
        best = est_cost(b_intra, C);
        mode = INTRA;
        if (ncol <= int(cfg.palette_max)) {
          for (int k : used_slots) pal.push_back({hcnt[size_t(k)], hkey[size_t(k)]});
          std::sort(pal.begin(), pal.end(),
                    [](auto& a, auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
          for (size_t i = 0; i < pal.size(); i++) {
            size_t k = size_t((pal[i].second * 0x9E3779B1u) >> 22) & (HS - 1);
            while (hkey[k] != pal[i].second) k = (k + 1) & (HS - 1);
            hpos[k] = int(i);
          }
          for (int y = 0; y < th; y++) {
            const uint8_t* q = cur + (size_t(y0 + y) * G.W + size_t(x0)) * size_t(C);
            for (int x = 0; x < tw; x++, q += C) {
              uint32_t col = uint32_t(q[0]) | uint32_t(q[1]) << 8 | uint32_t(q[2]) << 16 |
                             (C == 4 ? uint32_t(q[3]) << 24 : 0u);
              size_t k = size_t((col * 0x9E3779B1u) >> 22) & (HS - 1);
              while (hkey[k] != col) k = (k + 1) & (HS - 1);
              idx[size_t(y * tw + x)] = uint8_t(hpos[k]);
            }
          }
          EncIO pio{&b_pal};
          b_pal.clear();
          pal_tile<false>(pio, idx.data(), tw, th, ncol);
          // side cost: colours ~6 bits/byte after entropy coding, plus size symbol
          int64_t c = est_cost(b_pal, 1) + int64_t(ncol) * C * 6 * 256 + 8 * 256;
          if (c < best) {
            best = c;
            mode = PAL;
          }
        }
        if (!key) {
          int cands[2] = {0, hits[t][0] > 0 ? hits[t][0] : leftvec > 0 ? leftvec : vecs.size() > 1 ? 1 : -1};
          load_planes(G, prev.data(), x0, y0, tw, th, zp);
          for (int k = 0; k < 2; k++) {
            int c = cands[k];
            if (c < 0 || (k == 1 && c == 0)) continue;
            Vec v = vecs[size_t(c)];
            if (!ref_in_bounds(G, x0, y0, tw, th, v)) continue;
            const bool nz = v.dx || v.dy;  // same rule as the decoder: zero vector => 2 candidates
            if (nz) load_planes(G, prev.data(), x0 + v.dx, y0 + v.dy, tw, th, rp);
            EncIO iio{&b_inter2};
            b_inter2.clear();
            mix_tile<false>(iio, cp, nz ? rp : zp, nz ? zp : nullptr, err, tw, th, C);
            int64_t cost = est_cost(b_inter2, C) + (k ? 8 * 256 : 0);
            if (cost < best) {
              best = cost;
              mode = INTER;
              vi = c;
              std::swap(b_inter, b_inter2);
            }
          }
        }
        for (int k : used_slots) hused[size_t(k)] = 0;
      } else if (ncol) {
        for (int k : used_slots) hused[size_t(k)] = 0;
      }
      emit(C_MODE + prevmode, mode);
      prevmode = mode;
      S.modes[mode]++;
      switch (mode) {
        case SKIP:
          break;
        case MOVE:
        case INTER:
          emit(C_MV, vi);
          if (mode == INTER) emit_buf(b_inter);
          break;
        case SOLID: {
          const uint8_t* q = cur + (size_t(y0) * G.W + size_t(x0)) * size_t(C);
          for (int c = 0; c < C; c++) emit(C_SOLID + c, q[c]);
          break;
        }
        case PAL:
          emit(C_PALN, ncol - 2);
          for (auto& pc : pal)
            for (int c = 0; c < C; c++) emit(C_PALC + c, int(pc.second >> (8 * c) & 255));
          emit_buf(b_pal);
          break;
        case INTRA:
          emit_buf(b_intra);
          break;
      }
      int myvec = (mode == MOVE || mode == INTER) && vi > 0 ? vi : -1;
      leftvec = myvec;
      upvec[tx] = myvec;
    }
  }
}

FrameStats Encoder::encode(const uint8_t* pixels, std::vector<uint8_t>& out, bool force_key) {
  Impl& E = *p_;
  const Geo& G = E.g;
  const size_t fbytes = size_t(G.W) * G.H * G.C;
  const bool key = force_key || !E.have_prev || (E.info.keyint && E.since_key >= E.info.keyint);
  const uint32_t ns = std::min(E.cfg.slices, G.TH);
  const size_t ntiles = size_t(G.TW) * G.TH;
  E.changed.assign(ntiles, 1);
  E.hits.assign(ntiles, {-1, -1});
  E.vecs.clear();
  using clk = std::chrono::steady_clock;
  auto t0 = clk::now();
  double tsec[5] = {};
  auto lap = [&](int k) {
    auto t = clk::now();
    tsec[k] += std::chrono::duration<double>(t - t0).count();
    t0 = t;
  };
  if (!key) {
    E.pool->run(G.TH, [&](uint32_t ty) {
      for (uint32_t tx = 0; tx < G.TW; tx++) {
        int x0 = int(tx * G.T), y0 = int(ty * G.T);
        int tw = std::min(int(G.T), int(G.W) - x0), th = std::min(int(G.T), int(G.H) - y0);
        E.changed[size_t(ty) * G.TW + tx] = !block_eq(G, pixels, E.prev.data(), x0, y0, tw, th, Vec{0, 0});
      }
    });
    lap(0);
    E.search(pixels);
    lap(1);
  }
  E.slices.resize(ns);
  E.pool->run(ns, [&](uint32_t s) { E.model_slice(pixels, key, s, ns); });
  lap(2);
  std::vector<uint32_t> hist(size_t(NCTX) * 256, 0);
  for (auto& s : E.slices)
    for (size_t i = 0; i < hist.size(); i++) hist[i] += s.hist[i];
  // Per context: use the backward-adaptive table (from history, free) unless an explicit table is
  // cheaper including its serialized size, or the history lacks a symbol used now. Integer costs.
  if (key) std::fill(E.acc.begin(), E.acc.end(), 0u);
  std::vector<Table> tabs(NCTX);
  std::vector<uint8_t> fresh_bytes, newtab(NCTX, 0);
  auto bits = [](const uint32_t* h, const Table& t) {
    int64_t b = 0;
    for (int v = 0; v < 256; v++)
      if (h[v]) b += int64_t(h[v]) * (int64_t(kProbBits) * 256 - lg256(t.freq[v]));
    return b;
  };
  for (int c = 0; c < NCTX; c++) {
    const uint32_t* h = &hist[size_t(c) * 256];
    Table fresh, adapt;
    build_table(h, fresh);
    if (!fresh.present) continue;
    build_adaptive(&E.acc[size_t(c) * 256], adapt);
    bool usable = adapt.present;
    for (int v = 0; v < 256 && usable; v++) usable = !h[v] || adapt.freq[v];
    fresh_bytes.clear();
    write_table(fresh_bytes, fresh);
    if (!usable || bits(h, adapt) > bits(h, fresh) + int64_t(fresh_bytes.size()) * 8 * 256) {
      tabs[size_t(c)] = fresh;
      newtab[size_t(c)] = 1;
    } else {
      tabs[size_t(c)] = adapt;
    }
  }
  for (int c = 0; c < NCTX; c++) history_add(&E.acc[size_t(c) * 256], &hist[size_t(c) * 256]);
  lap(3);
  E.pool->run(ns, [&](uint32_t s) { rans_encode(E.slices[s].syms, tabs.data(), E.slices[s].out); });

  std::vector<uint8_t> pay;
  put8(pay, uint32_t(E.vecs.size()));
  for (const Vec& v : E.vecs) {
    put16(pay, uint32_t(uint16_t(int16_t(v.dx))));
    put16(pay, uint32_t(uint16_t(int16_t(v.dy))));
  }
  uint8_t bm[(NCTX + 7) / 8] = {};
  for (int c = 0; c < NCTX; c++)
    if (newtab[size_t(c)]) bm[c >> 3] |= uint8_t(1u << (c & 7));
  pay.insert(pay.end(), bm, bm + sizeof bm);
  const size_t tab0 = pay.size();
  for (int c = 0; c < NCTX; c++)
    if (newtab[size_t(c)]) write_table(pay, tabs[size_t(c)]);
  const uint32_t table_bytes = uint32_t(pay.size() - tab0);
  for (auto& s : E.slices) putv(pay, uint32_t(s.out.size()));
  for (auto& s : E.slices) pay.insert(pay.end(), s.out.begin(), s.out.end());

  const size_t start = out.size();
  out.insert(out.end(), kFrameMagic, kFrameMagic + 4);
  put32(out, uint32_t(pay.size()));
  put32(out, E.frame_no);
  put8(out, key ? 0 : 1);
  put8(out, ns);
  put16(out, 0);
  put32(out, crc32(pay.data(), pay.size()));
  out.insert(out.end(), pay.begin(), pay.end());

  FrameStats st;
  st.key = key;
  for (int c = 0; c < NCTX; c++) {
    const int grp = c < C_SOLID ? 0 : c < C_PALN ? 1 : c < C_INTRA ? 2 : c < C_INTER ? 3 : 4;
    for (int v = 0; v < 256; v++)
      if (uint32_t h = hist[size_t(c) * 256 + size_t(v)])
        st.coded[grp] += h * std::log2(double(kProbScale) / tabs[size_t(c)].freq[v]) / 8;
  }
  st.bytes = uint32_t(out.size() - start);
  st.table_bytes = table_bytes;
  lap(4);
  for (int k = 0; k < 5; k++) st.seconds[k] = tsec[k];
  for (auto& s : E.slices)
    for (int m = 0; m < NMODES; m++) st.tiles[m] += s.modes[m];
  E.index.push_back(E.pos | (key ? 1ull << 63 : 0));
  E.pos += st.bytes;
  E.prev.assign(pixels, pixels + fbytes);
  E.have_prev = true;
  E.since_key = key ? 1 : E.since_key + 1;
  E.frame_no++;
  return st;
}

std::vector<uint8_t> Encoder::finish() {
  std::vector<uint8_t> o(kIndexMagic, kIndexMagic + 4), ent;
  put32(o, uint32_t(p_->index.size()));
  for (uint64_t e : p_->index) put64(ent, e);
  o.insert(o.end(), ent.begin(), ent.end());
  put32(o, crc32(ent.data(), ent.size()));
  o.insert(o.end(), kEndMagic, kEndMagic + 4);
  put32(o, 0);
  put64(o, p_->pos);
  return o;
}

// ================================================================ decoder
struct Decoder::Impl {
  StreamInfo info;
  Geo g{};
  bool opened = false, have_prev = false;
  std::vector<uint8_t> prev, cur;
  std::vector<uint32_t> luts[NCTX];
  std::vector<uint32_t> acc = std::vector<uint32_t>(size_t(NCTX) * 256);  // table history
  bool lut_adaptive[NCTX] = {};  // luts[c] == table built from current acc
  std::unique_ptr<Pool> pool;
  std::string err;
};

Decoder::Decoder() : p_(new Impl) {}
Decoder::~Decoder() { delete p_; }
const StreamInfo& Decoder::info() const { return p_->info; }
const std::string& Decoder::error() const { return p_->err; }
void Decoder::reset() { p_->have_prev = false; }

bool Decoder::open(const uint8_t* d, size_t n) {
  Impl& D = *p_;
  D.opened = D.have_prev = false;
  if (n < kHeaderSize || std::memcmp(d, kFileMagic, 4)) return D.err = "not a WSC stream", false;
  if (rd16(d + 4) != kVersion) return D.err = "unsupported WSC version", false;
  if (rd16(d + 6) != kHeaderSize) return D.err = "bad header size", false;
  StreamInfo s;
  s.width = rd32(d + 8);
  s.height = rd32(d + 12);
  s.channels = d[16];
  s.tile_log2 = d[17];
  if (rd16(d + 18) != 0) return D.err = "unknown header flags", false;
  s.fps_num = rd32(d + 20);
  s.fps_den = rd32(d + 24);
  s.keyint = rd32(d + 28);
  if (!valid_info(s)) return D.err = "invalid stream parameters", false;
  D.info = s;
  D.g = make_geo(s);
  size_t fb = size_t(s.width) * s.height * s.channels;
  D.prev.assign(fb, 0);
  D.cur.assign(fb, 0);
  D.opened = true;
  return true;
}

bool Decoder::frame_header(const uint8_t* d, size_t n, uint32_t& payload, bool& key) const {
  if (n < kFrameHeaderSize || std::memcmp(d, kFrameMagic, 4) || d[12] > 1) return false;
  payload = rd32(d + 4);
  key = d[12] == 0;
  return true;
}

bool Decoder::decode(const uint8_t* rec, size_t n, uint8_t* out, uint32_t threads) {
  Impl& D = *p_;
  if (!D.opened) return D.err = "decoder not opened", false;
  const Geo& G = D.g;
  try {
    uint32_t payload;
    bool key;
    if (!frame_header(rec, n, payload, key)) fail("bad frame record header");
    if (payload != n - kFrameHeaderSize) fail("frame record length mismatch");
    const uint32_t ns = rec[13];
    if (ns < 1 || ns > G.TH) fail("bad slice count");
    if (rd16(rec + 14) != 0) fail("reserved frame bits set");
    const uint8_t* pay = rec + kFrameHeaderSize;
    if (crc32(pay, payload) != rd32(rec + 16)) fail("frame CRC mismatch");
    if (!key && !D.have_prev) fail("inter frame without reference");
    D.have_prev = false;  // until this frame decodes completely
    Reader r{pay, pay + payload};
    std::vector<Vec> vecs(r.u8());
    if (key && !vecs.empty()) fail("keyframe carries vectors");
    for (Vec& v : vecs) {
      v.dx = int16_t(r.u16());
      v.dy = int16_t(r.u16());
    }
    const uint8_t* bm = r.take((NCTX + 7) / 8);
    if (key) {
      std::fill(D.acc.begin(), D.acc.end(), 0u);
      std::fill(std::begin(D.lut_adaptive), std::end(D.lut_adaptive), false);
    }
    for (int c = 0; c < NCTX; c++) {
      if (bm[c >> 3] >> (c & 7) & 1) {
        read_table(r, D.luts[c]);
        D.lut_adaptive[c] = false;
      } else if (!D.lut_adaptive[c]) {
        Table t;
        build_adaptive(&D.acc[size_t(c) * 256], t);
        if (t.present) table_to_lut(t, D.luts[c]);
        else D.luts[c].clear();
        D.lut_adaptive[c] = true;
      }
    }
    if (bm[(NCTX - 1) >> 3] >> ((NCTX - 1) % 8 + 1)) fail("unused table bits set");
    std::vector<uint32_t> ssz(ns);
    uint64_t total = 0;
    for (auto& z : ssz) total += (z = r.var());
    if (total != r.left()) fail("slice sizes do not match payload");
    std::vector<const uint8_t*> sp(ns);
    for (uint32_t s = 0; s < ns; s++) sp[s] = r.take(ssz[s]);

    std::vector<std::string> errs(ns);
    std::vector<std::vector<uint32_t>> shist(ns, std::vector<uint32_t>(size_t(NCTX) * 256, 0));
    threads = std::clamp(threads, 1u, 256u);
    if (!D.pool || D.pool->size() != threads) D.pool = std::make_unique<Pool>(threads);
    D.pool->run(ns, [&](uint32_t s) {
      try {
        const int C = int(G.C), T = int(G.T);
        DecIO io;
        io.init(sp[s], ssz[s], D.luts, shist[s].data());
        std::vector<uint8_t> work(size_t(T) * T * 24), idx(size_t(T) * T);
        uint8_t *cp[4], *rp[4], *r0[4];
        uint8_t* err = work.data() + size_t(12) * T * T;
        for (int p = 0; p < 4; p++) {
          cp[p] = work.data() + size_t(p) * T * T;
          rp[p] = cp[p] + size_t(4) * T * T;
          r0[p] = rp[p] + size_t(4) * T * T;
        }
        uint8_t palc[kMaxPalette][4];
        int prevmode = SKIP;
        const uint8_t* prevf = D.prev.data();
        uint8_t* curf = D.cur.data();
        for (uint32_t ty = slice_row(s, ns, G.TH); ty < slice_row(s + 1, ns, G.TH); ty++)
          for (uint32_t tx = 0; tx < G.TW; tx++) {
            const int x0 = int(tx) * T, y0 = int(ty) * T;
            const int tw = std::min(T, int(G.W) - x0), th = std::min(T, int(G.H) - y0);
            int mode = io.get(C_MODE + prevmode);
            if (mode >= NMODES) fail("bad tile mode");
            if (key && (mode == SKIP || mode == MOVE || mode == INTER)) fail("inter tile in keyframe");
            prevmode = mode;
            Vec v{0, 0};
            if (mode == MOVE || mode == INTER) {
              size_t vi = size_t(io.get(C_MV));
              if (vi >= vecs.size()) fail("vector index out of range");
              v = vecs[vi];
              if (!ref_in_bounds(G, x0, y0, tw, th, v)) fail("vector points outside frame");
            }
            switch (mode) {
              case SKIP:
              case MOVE:
                copy_block(G, curf, prevf, x0, y0, tw, th, v);
                break;
              case SOLID: {
                uint8_t col[4];
                for (int c = 0; c < C; c++) col[c] = uint8_t(io.get(C_SOLID + c));
                for (int y = 0; y < th; y++) {
                  uint8_t* q = curf + (size_t(y0 + y) * G.W + size_t(x0)) * size_t(C);
                  for (int x = 0; x < tw; x++, q += C) std::memcpy(q, col, size_t(C));
                }
                break;
              }
              case PAL: {
                int np = io.get(C_PALN) + 2;
                if (np > kMaxPalette) fail("palette too large");
                for (int k = 0; k < np; k++)
                  for (int c = 0; c < C; c++) palc[k][c] = uint8_t(io.get(C_PALC + c));
                pal_tile<true>(io, idx.data(), tw, th, np);
                for (int y = 0; y < th; y++) {
                  uint8_t* q = curf + (size_t(y0 + y) * G.W + size_t(x0)) * size_t(C);
                  for (int x = 0; x < tw; x++, q += C) std::memcpy(q, palc[idx[size_t(y * tw + x)]], size_t(C));
                }
                break;
              }
              case INTRA:
                intra_tile<true>(io, cp, tw, th, C);
                store_planes(G, curf, x0, y0, tw, th, cp);
                break;
              case INTER:
                load_planes(G, prevf, x0 + v.dx, y0 + v.dy, tw, th, rp);
                if (v.dx || v.dy) load_planes(G, prevf, x0, y0, tw, th, r0);
                mix_tile<true>(io, cp, rp, (v.dx || v.dy) ? r0 : nullptr, err, tw, th, C);
                store_planes(G, curf, x0, y0, tw, th, cp);
                break;
            }
          }
        io.finish();
      } catch (const Fail& f) {
        errs[s] = f.msg;
      } catch (const std::bad_alloc&) {
        errs[s] = "out of memory";
      }
    });
    for (auto& e : errs)
      if (!e.empty()) {
        D.err = e;
        D.have_prev = false;
        return false;
      }
    for (uint32_t k = 1; k < ns; k++)
      for (size_t i = 0; i < shist[0].size(); i++) shist[0][i] += shist[k][i];
    for (int c = 0; c < NCTX; c++) {
      const uint32_t* h = &shist[0][size_t(c) * 256];
      if (std::any_of(h, h + 256, [](uint32_t v) { return v != 0; })) {
        history_add(&D.acc[size_t(c) * 256], h);
        D.lut_adaptive[c] = false;
      }
    }
  } catch (const Fail& f) {
    D.err = f.msg;
    D.have_prev = false;  // any failure invalidates the reference: resume at the next keyframe
    return false;
  }
  std::swap(D.prev, D.cur);
  D.have_prev = true;
  std::memcpy(out, D.prev.data(), D.prev.size());
  return true;
}

// ================================================================ helpers
std::vector<uint8_t> encode_all(const StreamInfo& info, const EncoderConfig& cfg,
                                const std::vector<std::vector<uint8_t>>& frames) {
  Encoder e(info, cfg);
  std::vector<uint8_t> o = e.header();
  for (auto& f : frames) e.encode(f.data(), o);
  auto t = e.finish();
  o.insert(o.end(), t.begin(), t.end());
  return o;
}

bool decode_all(const uint8_t* d, size_t n, std::vector<std::vector<uint8_t>>& frames, std::string& err,
                uint32_t threads) {
  frames.clear();
  Decoder dec;
  if (!dec.open(d, n)) return err = dec.error(), false;
  const StreamInfo& s = dec.info();
  const size_t fb = size_t(s.width) * s.height * s.channels;
  size_t pos = Decoder::kHeaderSize;
  while (pos < n) {
    if (n - pos >= 4 && !std::memcmp(d + pos, kIndexMagic, 4)) {
      std::vector<uint64_t> off;
      std::vector<uint8_t> key;
      if (!read_index(d, n, off, key, err)) return false;
      if (off.size() != frames.size()) return err = "index frame count mismatch", false;
      return true;
    }
    uint32_t pl;
    bool key;
    if (!dec.frame_header(d + pos, n - pos, pl, key)) return err = "bad frame record", false;
    if (uint64_t(pl) > n - pos - Decoder::kFrameHeaderSize) return err = "truncated frame", false;
    frames.emplace_back(fb);
    if (!dec.decode(d + pos, Decoder::kFrameHeaderSize + pl, frames.back().data(), threads))
      return err = dec.error(), false;
    pos += Decoder::kFrameHeaderSize + pl;
  }
  err = "stream has no index (truncated at a frame boundary)";
  return false;
}

bool read_index(const uint8_t* d, size_t n, std::vector<uint64_t>& off, std::vector<uint8_t>& key,
                std::string& err) {
  off.clear();
  key.clear();
  if (n < Decoder::kHeaderSize + 16 || std::memcmp(d + n - 16, kEndMagic, 4)) return err = "no trailer", false;
  uint64_t io = rd64(d + n - 8);
  if (io < Decoder::kHeaderSize || io > n - 16 || n - 16 - io < 12 || std::memcmp(d + io, kIndexMagic, 4))
    return err = "bad index offset", false;
  uint64_t cnt = rd32(d + io + 4);
  if ((n - 16 - io - 12) != cnt * 8) return err = "bad index size", false;
  const uint8_t* e = d + io + 8;
  if (crc32(e, size_t(cnt * 8)) != rd32(e + cnt * 8)) return err = "index CRC mismatch", false;
  uint64_t lastoff = 0;
  for (uint64_t i = 0; i < cnt; i++) {
    uint64_t v = rd64(e + i * 8), o = v & ~(1ull << 63);
    if (o < Decoder::kHeaderSize || o + Decoder::kFrameHeaderSize > io || (i && o <= lastoff) ||
        std::memcmp(d + o, kFrameMagic, 4))
      return err = "bad index entry", false;
    lastoff = o;
    off.push_back(o);
    key.push_back(uint8_t(v >> 63));
  }
  return true;
}

}  // namespace wsc
