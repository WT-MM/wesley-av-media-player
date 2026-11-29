/* WSC (WAM Screen Codec) research codec, C ABI. Implemented in Rust (crate wsc-ffi);
 * link libwsc_ffi.a (static) or libwsc_ffi.dylib. Decodes bitstream v1 and v2 (research/wsc/DESIGN.md).
 *
 * Threading: an encoder/decoder object must not be used from two threads at once; distinct
 * objects are independent. Buffers returned by wsc_encoder_* are owned by the encoder and are
 * valid until the next call on that encoder. Pointer arguments must be valid for the given length.
 * Pixel layout: interleaved 8-bit, 3 or 4 channels, any order with "green" second (RGB, BGRA, ...).
 */
#ifndef WSC_H
#define WSC_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define WSC_HEADER_SIZE 32
#define WSC_FRAME_HEADER_SIZE 20

typedef struct {
  uint32_t width, height, channels, fps_num, fps_den, keyint, tile_log2;
  uint32_t version;    /* bitstream 1 or 2; 0 = default (2) */
  uint32_t near_delta; /* v2: 0 = lossless; d > 0 allows near-lossless tiles (error <= d) */
} wsc_stream_info;

typedef struct {
  uint32_t slices;        /* part of the bitstream; default 16 */
  uint32_t threads;       /* worker threads; never changes the output */
  uint32_t palette_max;   /* 2..254 */
  uint32_t motion_search; /* 0/1 */
} wsc_encoder_config;

typedef struct WscEncoder wsc_encoder;
typedef struct WscDecoder wsc_decoder;

void wsc_stream_info_default(wsc_stream_info* info);
void wsc_encoder_config_default(wsc_encoder_config* cfg);

wsc_encoder* wsc_encoder_new(const wsc_stream_info* info, const wsc_encoder_config* cfg); /* NULL if invalid */
void wsc_encoder_free(wsc_encoder* e);
const uint8_t* wsc_encoder_header(wsc_encoder* e, size_t* out_len);
const uint8_t* wsc_encoder_encode(wsc_encoder* e, const uint8_t* pixels, size_t len, int force_key,
                                  size_t* out_len); /* NULL on error */
const uint8_t* wsc_encoder_finish(wsc_encoder* e, size_t* out_len);

wsc_decoder* wsc_decoder_new(void);
void wsc_decoder_free(wsc_decoder* d);
int wsc_decoder_open(wsc_decoder* d, const uint8_t* header, size_t len, wsc_stream_info* info); /* 0 ok, -1 error */
int wsc_frame_header(const uint8_t* data, size_t len, uint32_t* payload, int* is_key);          /* -1: not a frame */
int wsc_decoder_decode(wsc_decoder* d, const uint8_t* rec, size_t len, uint8_t* out, size_t out_len,
                       uint32_t threads); /* 0 ok, -1 error */
void wsc_decoder_reset(wsc_decoder* d);
const char* wsc_decoder_error(const wsc_decoder* d);

#ifdef __cplusplus
}
#endif
#endif
