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
  uint32_t flags;         /* WSC_ASYNC_REGIONS | WSC_LOW_POWER; default 0 */
} wsc_encoder_config;

/* v3: collect each frame's region AUs while the next frame is coded. wsc_encoder_encode then
 * returns the PREVIOUS frame's record (zero, one or two records per call; wsc_frame_header splits
 * them) and wsc_encoder_finish returns the last frame's record before the index. */
#define WSC_ASYNC_REGIONS 1u
/* Low-power profile: fewer mode trials (no intra block copy, long-term reference or BLEND, one
 * MIX candidate). Combine with tile_log2 = 5 (32 px tiles). */
#define WSC_LOW_POWER 2u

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

/* ---- v3 hybrid streams: natural-content ("video in a window") regions carried as hardware HEVC.
 * Pixels outside regions are exact; region pixels are lossy. WSC never references region pixels,
 * so the WSC part is bit-exact whichever HEVC decoder fills the regions. */
typedef struct {
  uint32_t slot, x, y, width, height; /* pixels; width/height even */
  int32_t idr;                        /* random access point (parameter sets present) */
  const uint8_t* data;                /* HEVC AU, 4-byte length-prefixed NAL units */
  size_t data_len;
  uint32_t param_count;               /* VPS/SPS/PPS on IDR */
  const uint8_t* params[8];
  size_t param_len[8];
} wsc_region;

/* Encoder (stream version 3 only): 0 = regions enabled (VideoToolbox), -1 = unavailable (pure WSC).
 * bits_per_pixel: per-frame budget for region pixels; 0 = default (8 Mb/s at 1080p60 equivalent). */
int wsc_encoder_enable_regions(wsc_encoder* e, double bits_per_pixel);
/* Decoder: composite regions with VideoToolbox (else region pixels are grey; see wsc_decoder_region). */
int wsc_decoder_enable_videotoolbox(wsc_decoder* d);
/* Regions of the last decoded frame (valid until the next call on the decoder). */
uint32_t wsc_decoder_region_count(const wsc_decoder* d);
int wsc_decoder_region(const wsc_decoder* d, uint32_t i, wsc_region* out); /* 0 ok, -1 out of range */

#ifdef __cplusplus
}
#endif
#endif
