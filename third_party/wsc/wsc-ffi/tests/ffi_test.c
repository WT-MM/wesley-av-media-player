/* C smoke test for the WSC C ABI: encode synthetic frames, decode, compare; reject corruption. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wsc.h"

int main(void) {
  wsc_stream_info info;
  wsc_encoder_config cfg;
  wsc_stream_info_default(&info);
  wsc_encoder_config_default(&cfg);
  info.width = 200; info.height = 120; info.channels = 4; info.keyint = 5;
  cfg.threads = 2;
  size_t fb = (size_t)info.width * info.height * 4, n, cap = 1 << 22, len = 0;
  uint8_t* stream = malloc(cap);
  uint8_t* frames = malloc(fb * 8);
  for (size_t i = 0; i < fb * 8; i++) frames[i] = (uint8_t)((i / 4 % 200 / 20) * 25 + (i / fb) * 3 * (i % 7 == 0));
  wsc_encoder* e = wsc_encoder_new(&info, &cfg);
  if (!e) { puts("encoder_new failed"); return 1; }
  const uint8_t* p = wsc_encoder_header(e, &n); memcpy(stream + len, p, n); len += n;
  for (int f = 0; f < 8; f++) {
    p = wsc_encoder_encode(e, frames + f * fb, fb, 0, &n);
    if (!p) { puts("encode failed"); return 1; }
    memcpy(stream + len, p, n); len += n;
  }
  p = wsc_encoder_finish(e, &n); memcpy(stream + len, p, n); len += n;
  wsc_encoder_free(e);

  wsc_decoder* d = wsc_decoder_new();
  wsc_stream_info got;
  if (wsc_decoder_open(d, stream, len, &got) || got.width != 200) { printf("open: %s\n", wsc_decoder_error(d)); return 1; }
  uint8_t* out = malloc(fb);
  size_t pos = WSC_HEADER_SIZE;
  for (int f = 0; f < 8; f++) {
    uint32_t pl; int key;
    if (wsc_frame_header(stream + pos, len - pos, &pl, &key)) { puts("bad record"); return 1; }
    if (wsc_decoder_decode(d, stream + pos, WSC_FRAME_HEADER_SIZE + pl, out, fb, 2)) { printf("decode: %s\n", wsc_decoder_error(d)); return 1; }
    if (memcmp(out, frames + f * fb, fb)) { printf("frame %d mismatch\n", f); return 1; }
    pos += WSC_FRAME_HEADER_SIZE + pl;
  }
  stream[WSC_HEADER_SIZE + 30] ^= 0x40;
  wsc_decoder_reset(d);
  uint32_t pl; int key;
  wsc_frame_header(stream + WSC_HEADER_SIZE, len, &pl, &key);
  if (wsc_decoder_decode(d, stream + WSC_HEADER_SIZE, WSC_FRAME_HEADER_SIZE + pl, out, fb, 1) == 0) { puts("corruption accepted"); return 1; }
  printf("ffi ok (%zu bytes, corruption rejected: %s)\n", len, wsc_decoder_error(d));
  wsc_decoder_free(d);

  /* v3 hybrid: a noisy 128x96 "video" over flat content; regions need VideoToolbox. */
  {
    wsc_stream_info hi;
    wsc_stream_info_default(&hi);
    hi.width = 320; hi.height = 240; hi.version = 3;
    wsc_encoder* he = wsc_encoder_new(&hi, &cfg);
    if (!he) { puts("v3 encoder_new failed"); return 1; }
    if (wsc_encoder_enable_regions(he, 0) != 0) {
      puts("ffi hybrid: no hardware HEVC encoder, skipped");
    } else {
      size_t hfb = 320 * 240 * 3, hlen = 0;
      uint8_t* hs = malloc(cap);
      uint8_t* hf = malloc(hfb * 12);
      unsigned seed = 1;
      for (int f = 0; f < 12; f++)
        for (size_t i = 0; i < hfb; i++) {
          size_t px = i / 3, x = px % 320, y = px / 320;
          seed = seed * 1103515245u + 12345u;
          hf[f * hfb + i] = (x >= 96 && x < 224 && y >= 64 && y < 160) ? (uint8_t)(seed >> 16) : (uint8_t)(200 - (x / 40) * 10);
        }
      p = wsc_encoder_header(he, &n); memcpy(hs + hlen, p, n); hlen += n;
      for (int f = 0; f < 12; f++) { p = wsc_encoder_encode(he, hf + f * hfb, hfb, 0, &n); if (!p) { puts("v3 encode failed"); return 1; } memcpy(hs + hlen, p, n); hlen += n; }
      p = wsc_encoder_finish(he, &n); memcpy(hs + hlen, p, n); hlen += n;
      wsc_decoder* hd = wsc_decoder_new();
      wsc_stream_info gi;
      if (wsc_decoder_open(hd, hs, hlen, &gi) || gi.version != 3) { puts("v3 open failed"); return 1; }
      if (wsc_decoder_enable_videotoolbox(hd)) { puts("decoder VT unavailable"); return 1; }
      uint8_t* ho = malloc(hfb);
      size_t hp = WSC_HEADER_SIZE;
      uint32_t regions_seen = 0;
      for (int f = 0; f < 12; f++) {
        uint32_t pl; int key;
        wsc_frame_header(hs + hp, hlen - hp, &pl, &key);
        if (wsc_decoder_decode(hd, hs + hp, WSC_FRAME_HEADER_SIZE + pl, ho, hfb, 2)) { printf("v3 decode: %s\n", wsc_decoder_error(hd)); return 1; }
        hp += WSC_FRAME_HEADER_SIZE + pl;
        uint32_t nr = wsc_decoder_region_count(hd);
        wsc_region rg = {0};
        if (nr && wsc_decoder_region(hd, 0, &rg)) { puts("region query failed"); return 1; }
        regions_seen += nr;
        for (size_t i = 0; i < hfb; i++) {
          size_t px = i / 3, x = px % 320, y = px / 320;
          int in = nr && x >= rg.x && x < rg.x + rg.width && y >= rg.y && y < rg.y + rg.height;
          if (!in && ho[i] != hf[f * hfb + i]) { printf("v3 frame %d: pixel outside region not exact\n", f); return 1; }
        }
      }
      if (!regions_seen) { puts("v3: no region detected"); return 1; }
      printf("ffi hybrid ok (%zu bytes, %u region frames, outside exact)\n", hlen, regions_seen);
      wsc_decoder_free(hd);
      free(ho); free(hf); free(hs);
    }
    wsc_encoder_free(he);
  }
  free(out); free(frames); free(stream);
  return 0;
}
