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
  free(out); free(frames); free(stream);
  return 0;
}
