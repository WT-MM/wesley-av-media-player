// 100 video and 200 audio Blocks in one Cluster, of which only the headers exist.
#include "mkw.h"
#include <string.h>

enum { PERIOD = 12000, PERIODS = 100 };

static int64_t film_read(void* context, uint64_t offset, uint8_t* into, size_t count) {
  (void)context;
  static const struct { uint64_t at; uint8_t head[7]; } blocks[] = {
      {0, {0xA3, 0x6A, 0xDD, 0x81, 0, 0, 0x80}},
      {11000 - 24, {0xA3, 0x41, 0xFD, 0x82, 0, 0, 0x80}},
      {11488, {0xA3, 0x41, 0xFD, 0x82, 0, 0, 0x80}}};
  for (uint64_t base = offset / PERIOD * PERIOD; base < offset + count; base += PERIOD)
    for (int b = 0; b < 3; ++b)
      for (int i = 0; i < 7; ++i) {
        const uint64_t at = base + blocks[b].at + i;
        if (at >= offset && at < offset + count) into[at - offset] = blocks[b].head[i];
      }
  return (int64_t)count;
}
static int32_t film_cancelled(void* context) { (void)context; return 0; }

uint64_t mkw_film_play(uint64_t passes) {
  static _Alignas(16) uint8_t state[32768];
  static mkw_frame frames[256];
  const mkw_limits limits = {64u << 20, 256u << 10, 1000000, 256, 16, 8};
  const mkw_track tracks[2] = {{1, 8u << 20, 1, 0}, {2, 256u << 10, 0, 1}};
  const uint64_t size = (uint64_t)PERIOD * PERIODS;
  uint64_t events = 0;
  mkw_event event = {0};
  mkw_init(state, &limits, tracks, 2, film_read, film_cancelled, 0, size);
  for (uint64_t i = 0; i < passes; ++i) {
    mkw_enter(state, MKW_CLUSTER_DATA, 0, size);
    int status;
    while ((status = mkw_next(state, &event, frames, 256)) == MKW_OK) ++events;
    if (status != MKW_END) return status;
  }
  return events;
}
