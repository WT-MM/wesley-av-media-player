// The bytes an open needs, read and nothing else: the floor for container work.
//   ref_io mp4 <file>        box headers, moov once, every sample table entry
//   ref_io mkv-sub <file> [window]  every block of one subtitle track, each header read
//                                   through one buffer of that many bytes (64 KiB)
//   ref_io mkv-map <file>    the same through mmap: only pages with headers are touched
//   ref_io mkv-cues <file>   the same through the Cues index: only the captions are read
//   ref_io mkv-open <file>   EBML head to the first cluster
//   ref_io frag <file>       every moof once and every sample it states; no media
//   ref_io flv <file>        every tag header, bodies skipped
//   ref_io ts <file>         both streams of a 188-byte TS put together, start codes made lengths
//   ref_io state <file>      read a state.tsv and split it into lines and fields
// Prints reads, bytes and milliseconds. Buffered (256 KiB) where it scans.
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int fd;
static uint64_t reads, bytes, fileSize;
static uint8_t buffer[256 << 10];
static uint64_t bufferAt;
static size_t bufferLength, window = sizeof buffer;

static const uint8_t* mapped;

static const uint8_t* at(uint64_t offset, size_t need) {
  if (mapped) return offset + need <= fileSize ? mapped + offset : NULL;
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
// SeekHead -> Cues -> each caption's block: its cluster's head for the time, then the block.
static uint64_t cues(uint64_t wanted) {
  uint32_t id; uint64_t size, found = 0, segment = 0, index = 0; int h;
  for (uint64_t o = 0; o < fileSize && (h = element(o, &id, &size));) {
    if (id == 0x18538067) { o += (uint64_t)h; segment = o; continue; }
    if (id == 0x114D9B74) { o += (uint64_t)h; continue; }
    if (id == 0x4DBB) {
      uint32_t target = 0; uint64_t position = 0;
      for (uint64_t e = o + (uint64_t)h, end = e + size; e < end;) {
        uint32_t i; uint64_t s; const int k = element(e, &i, &s);
        if (!k) return 0;
        if (i == 0x53AB) target = (uint32_t)be(at(e + (uint64_t)k, s), (int)s);
        if (i == 0x53AC) position = be(at(e + (uint64_t)k, s), (int)s);
        e += (uint64_t)k + s;
      }
      if (target == 0x1C53BB6B) index = segment + position;
    }
    if (index || id == 0x1F43B675) break;
    o += (uint64_t)h + size;
  }
  if (!index || !(h = element(index, &id, &size)) || id != 0x1C53BB6B) return 0;
  uint8_t* table = malloc(size);
  bytes += (uint64_t)pread(fd, table, size, (off_t)(index + (uint64_t)h)); ++reads;
  const uint64_t end = size;
  // The table is walked in place: point, positions, then track, cluster and relative offset.
  window = 4096;
  uint64_t track = 0, cluster = 0;
  for (uint64_t e = 0; e < end;) {
    const uint8_t* p = table + e;
    const int il = __builtin_clz((unsigned)p[0] << 24 | 1) + 1, sl = __builtin_clz((unsigned)p[il] << 24 | 1) + 1;
    const uint32_t i = (uint32_t)be(p, il);
    const uint64_t s = be(p + il, sl) & ((1ull << (7 * sl)) - 1);
    e += (uint64_t)(il + sl);
    if (i == 0xBB || i == 0xB7) continue;
    const uint64_t v = s <= 8 ? be(table + e, (int)s) : 0;
    if (i == 0xF7) track = v;
    if (i == 0xF1) cluster = v;
    if (i == 0xF0 && track == wanted) {
      uint32_t ci; uint64_t cs; const int ch = element(segment + cluster, &ci, &cs);
      uint32_t bi; uint64_t bs; const uint64_t block = segment + cluster + (uint64_t)ch + v;
      const int bh = ci == 0x1F43B675 ? element(block, &bi, &bs) : 0;
      if (bh && (bi == 0xA0 || bi == 0xA3) && at(block + (uint64_t)bh, bs)) ++found;
    }
    e += s;
  }
  free(table);
  return found;
}
// A fragmented MP4's own index: the moof boxes. Skips each mdat without reading it.
static uint64_t truns(const uint8_t* p, const uint8_t* end) {
  uint64_t samples = 0;
  for (; p + 8 <= end;) {
    const uint64_t length = be(p, 4);
    const uint32_t kind = (uint32_t)be(p + 4, 4);
    if (length < 8 || p + length > end) break;
    if (kind == 'traf') samples += truns(p + 8, p + length);
    if (kind == 'trun') {
      const uint32_t flags = (uint32_t)be(p + 9, 3);
      const uint64_t n = be(p + 12, 4);
      const int fields = __builtin_popcount(flags & 0xF00);
      const uint8_t* e = p + 16 + (flags & 1 ? 4 : 0) + (flags & 4 ? 4 : 0);
      uint64_t sum = 0;
      for (uint64_t i = 0; i < n * (uint64_t)fields && e + 4 <= p + length; ++i, e += 4) sum += be(e, 4);
      __asm__ volatile("" : : "r"(sum));
      samples += n;
    }
    p += length;
  }
  return samples;
}
static uint64_t frag(void) {
  uint64_t samples = 0;
  window = 32 << 10;
  for (uint64_t o = 0; o < fileSize;) {
    const uint8_t* p = at(o, 8);
    if (!p) break;
    const uint32_t kind = (uint32_t)be(p + 4, 4);
    const uint64_t length = be(p, 4) == 1 ? be(at(o, 16) + 8, 8) : be(p, 4);
    if (length < 8) break;
    if (kind == 'moof' && (p = at(o, length))) samples += truns(p + 8, p + length);
    o += length;
  }
  return samples;
}
static uint64_t flv(void) {
  uint64_t tags = 0;
  window = 4096;
  for (uint64_t o = 13; o + 11 <= fileSize; ++tags) {
    const uint8_t* p = at(o, 11);
    if (!p) break;
    o += 11 + be(p + 1, 3) + 4;
  }
  return tags;
}
// What playing a transport stream takes at least: every packet of the two lanes copied once,
// every picture searched for start codes and copied again with lengths (bench.cpp's floorPlay).
static uint64_t ts(void) {
  enum { Most = 8 << 20 };
  uint8_t *lane[2] = {malloc(Most), malloc(Most)}, *block = malloc(Most);
  size_t length[2] = {0, 0};
  uint64_t pictures = 0, out = 0;
  window = sizeof buffer / 188 * 188;
  for (uint64_t o = 0;; o += 188) {
    const uint8_t* p = o + 188 <= fileSize ? at(o, 188) : NULL;
    const int pid = p ? (p[1] & 0x1F) << 8 | p[2] : 0;
    if (p && pid != 0x100 && pid != 0x101) continue;
    for (int l = 0; l < 2; ++l) {
      if (!length[l] || (p && (pid != 0x100 + l || !(p[1] & 0x40)))) continue;
      const uint8_t *unit = lane[l], *end = unit + length[l], *from = NULL;
      if (l == 1) { memcpy(block, unit, length[l]); out += length[l]; }
      else {
        size_t n = 0;
        for (const uint8_t* q = unit + 2; (q = memchr(q, 1, (size_t)(end - q))) != NULL; ++q) {
          if (q[-1] || q[-2]) continue;
          if (from) { memcpy(block + n + 4, from, (size_t)(q - 2 - from)); n += 4 + (size_t)(q - 2 - from); }
          from = q + 1;
        }
        if (from) { memcpy(block + n + 4, from, (size_t)(end - from)); n += 4 + (size_t)(end - from); }
        out += n; ++pictures;
      }
      length[l] = 0;
    }
    if (!p) break;
    size_t skip = 4 + (p[3] & 0x20 ? 1 + p[4] : 0);
    if (p[1] & 0x40) skip += 9 + p[skip + 8];
    if (skip < 188 && length[pid & 1] + 188 <= Most) { memcpy(lane[pid & 1] + length[pid & 1], p + skip, 188 - skip); length[pid & 1] += 188 - skip; }
  }
  __asm__ volatile("" : : "r"(out), "r"(block));
  return pictures;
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
  if (!strncmp(argv[1], "mkv", 3)) window = argc > 3 ? strtoull(argv[3], NULL, 10) : 64 << 10;
  if (!strcmp(argv[1], "mkv-map")) {
    mapped = mmap(NULL, fileSize, PROT_READ, MAP_PRIVATE, fd, 0);
    madvise((void*)mapped, fileSize, MADV_RANDOM);
  }
  const uint64_t result = !strcmp(argv[1], "mkv-cues") ? cues(3) : !strcmp(argv[1], "mp4") ? mp4() : !strcmp(argv[1], "frag") ? frag() : !strcmp(argv[1], "flv") ? flv() : !strcmp(argv[1], "ts") ? ts() : !strcmp(argv[1], "state") ? state() : mkv(strcmp(argv[1], "mkv-open") != 0);
  printf("{\"result\":%llu,\"reads\":%llu,\"read_bytes\":%llu,\"ms\":%.3f}\n", result, reads, bytes,
         (double)(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t) / 1e6);
}
