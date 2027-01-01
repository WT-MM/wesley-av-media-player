// The bytes an open needs, read and nothing else: the floor for container work.
//   ref_io mp4 <file>        box headers, moov once, every sample table entry
//   ref_io mkv-sub <file>    every block of one subtitle track, block headers only
//   ref_io mkv-open <file>   EBML head to the first cluster
//   ref_io state <file>      read a state.tsv and split it into lines and fields
// Prints reads, bytes and milliseconds. Buffered (256 KiB) where it scans.
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int fd;
static uint64_t reads, bytes, fileSize;
static uint8_t buffer[256 << 10];
static uint64_t bufferAt;
static size_t bufferLength, window = sizeof buffer;

static const uint8_t* at(uint64_t offset, size_t need) {
  if (offset < bufferAt || offset + need > bufferAt + bufferLength) {
    ssize_t n = pread(fd, buffer, window, (off_t)offset);
    ++reads;
    if (n < (ssize_t)need) return NULL;
    bytes += (uint64_t)n; bufferAt = offset; bufferLength = (size_t)n;
  }
  return buffer + (offset - bufferAt);
}
static uint64_t be(const uint8_t* p, int n) { uint64_t v = 0; while (n--) v = v << 8 | *p++; return v; }

// Every sample's time, size and offset: what a player needs from the moov.
static uint64_t walkTables(const uint8_t* p, const uint8_t* end, uint64_t depth) {
  static uint64_t clock, span, samples;
  for (; p + 8 <= end;) {
    const uint64_t size = be(p, 4);
    const uint32_t kind = (uint32_t)be(p + 4, 4);
    if (size < 8 || p + size > end) break;
    const uint8_t* d = p + 8;
    switch (kind) {
      case 'trak': case 'mdia': case 'minf': case 'stbl': case 'edts': walkTables(d, p + size, depth + 1); break;
      case 'stts': case 'ctts': for (uint64_t i = 0, n = be(d + 4, 4); i < n; ++i) clock += be(d + 8 + 8 * i, 4) * be(d + 12 + 8 * i, 4); break;
      case 'stsz': for (uint64_t i = 0, n = be(d + 4, 4) ? 0 : be(d + 8, 4); i < n; ++i) { span += be(d + 12 + 4 * i, 4); ++samples; } break;
      case 'stco': case 'stss': for (uint64_t i = 0, n = be(d + 4, 4); i < n; ++i) span ^= be(d + 8 + 4 * i, 4); break;
      case 'co64': for (uint64_t i = 0, n = be(d + 4, 4); i < n; ++i) span ^= be(d + 8 + 8 * i, 8); break;
      case 'stsc': for (uint64_t i = 0, n = be(d + 4, 4); i < n; ++i) span += be(d + 12 + 12 * i, 4); break;
    }
    p += size;
  }
  __asm__ volatile("" : : "r"(clock), "r"(span));
  return samples;
}
static uint64_t mp4(void) {
  window = 16;
  for (uint64_t o = 0; o < fileSize;) {
    const uint8_t* p = at(o, 8);
    if (!p) break;
    uint64_t size = be(p, 4);
    const uint32_t kind = (uint32_t)be(p + 4, 4);
    if (size == 1) size = be(at(o, 16) + 8, 8);
    if (size < 8) break;
    if (kind == 'moov') {
      uint8_t* moov = malloc(size);
      bytes += (uint64_t)pread(fd, moov, size, (off_t)o); ++reads;
      const uint64_t samples = walkTables(moov + 8, moov + size, 0);
      free(moov);
      return samples;
    }
    o += size;
  }
  return 0;
}
// EBML ids and sizes. Returns the header length, 0 at the end.
static int element(uint64_t o, uint32_t* id, uint64_t* size) {
  const uint8_t* p = at(o, 1);
  if (!p) return 0;
  const int il = __builtin_clz((unsigned)p[0] << 24 | 1) + 1;
  p = at(o, (size_t)il + 1);
  if (!p) return 0;
  const int sl = __builtin_clz((unsigned)p[il] << 24 | 1) + 1;
  if (il > 4 || sl > 8 || !(p = at(o, (size_t)(il + sl)))) return 0;
  *id = (uint32_t)be(p, il);
  *size = be(p + il, sl) & ((1ull << (7 * sl)) - 1);
  return il + sl;
}
static uint64_t mkv(int subtitle) {
  window = 64 << 10;
  uint64_t found = 0, wanted = 0;
  uint32_t id; uint64_t size; int h;
  for (uint64_t o = 0; o < fileSize && (h = element(o, &id, &size)); ) {
    switch (id) {
      case 0x18538067: case 0x1654AE6B: case 0xA0: o += (uint64_t)h; continue;  // Segment, Tracks, BlockGroup: enter
      case 0x1F43B675: if (!subtitle) return o; o += (uint64_t)h; continue;      // Cluster
      case 0xAE: {  // TrackEntry: number and type
        uint64_t number = 0, type = 0;
        for (uint64_t e = o + (uint64_t)h, end = e + size; e < end;) {
          uint32_t i; uint64_t s; const int k = element(e, &i, &s);
          if (!k) break;
          if (i == 0xD7) number = be(at(e + (uint64_t)k, s), (int)s);
          if (i == 0x83) type = be(at(e + (uint64_t)k, s), (int)s);
          e += (uint64_t)k + s;
        }
        if (type == 0x11 && !wanted) wanted = number;
        break;
      }
      case 0xA3: case 0xA1: {
        const uint8_t* p = at(o + (uint64_t)h, 1);
        if (p && (uint64_t)(p[0] & 0x7f) == wanted) { ++found; at(o + (uint64_t)h, size); }
        break;
      }
    }
    o += (uint64_t)h + size;
  }
  return found;
}
static uint64_t state(void) {
  char* text = malloc(fileSize + 1);
  bytes = (uint64_t)read(fd, text, fileSize); ++reads;
  text[fileSize] = 0;
  uint64_t fields = 0;
  for (char* p = text; *p; ++p) fields += *p == '\t' || *p == '\n' || *p == ' ';
  free(text);
  return fields;
}
int main(int argc, char** argv) {
  if (argc < 3 || (fd = open(argv[2], O_RDONLY)) < 0) return 2;
  struct stat s; fstat(fd, &s); fileSize = (uint64_t)s.st_size;
  const uint64_t t = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
  const uint64_t result = !strcmp(argv[1], "mp4") ? mp4() : !strcmp(argv[1], "state") ? state() : mkv(!strcmp(argv[1], "mkv-sub"));
  printf("{\"result\":%llu,\"reads\":%llu,\"read_bytes\":%llu,\"ms\":%.3f}\n", result, reads, bytes,
         (double)(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t) / 1e6);
}
