/* The C ABI of src/editor/rust (crate wam-editor-core). Hand-written; the
 * crate's ffi.rs is the implementation and its tests drive every entry. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Streaming audio peaks over mono little-endian s16 PCM. */
typedef struct WamPeaks WamPeaks;
WamPeaks *wam_peaks_new(uint32_t samples_per_bucket, uint32_t max_buckets);
void wam_peaks_push(WamPeaks *peaks, const uint8_t *data, size_t len);
size_t wam_peaks_finish(WamPeaks *peaks);
/* (min, max) byte pairs, 128 = silence; returns buckets copied. */
size_t wam_peaks_copy(const WamPeaks *peaks, uint8_t *out, size_t capacity);
void wam_peaks_free(WamPeaks *peaks);

/* Draws peak pairs into a width x height premultiplied RGBA strip. */
bool wam_waveform_render(const uint8_t *pairs, size_t buckets, uint32_t width, uint32_t height,
                         uint32_t rgba, uint8_t *out, size_t out_len);

/* Derived-media cache. */
enum { WAM_CACHE_FILMSTRIP = 1, WAM_CACHE_PEAKS = 2 };
uint64_t wam_cache_key(const uint8_t *path, size_t len, uint64_t size, int64_t mtime_ns, uint32_t kind);
size_t wam_cache_evict(const uint64_t *sizes, const int64_t *last_used, size_t count, uint64_t budget,
                       uint8_t *marks);

/* Mixing, metering, compositing (the export's curves). */
double wam_clip_gain(double t, double length, double fade_in, double fade_out, int32_t gain_cdb);
double wam_peak_dbfs(const uint8_t *pairs, size_t count, double gain);
double wam_meter_step(double shown_db, double input_db, double dt, double fall_db_per_s);
void wam_place(double frame_w, double frame_h, double src_w, double src_h, int32_t scale, int32_t pos_x,
               int32_t pos_y, double *out);

/* Colour effects as a 3D LUT (red fastest); the export's and preview's one grade. */
bool wam_color_lut(int32_t exposure_cev, int32_t contrast, int32_t saturation, int32_t temperature, uint32_t size,
                   float *out, size_t out_len);

/* Keyframes: the value at t, and the same function as an FFmpeg expression of `var`. */
double wam_key_segment(double from, double to, double fraction, bool ease);
double wam_keys_eval(const double *ats, const double *values, const uint8_t *eases, size_t count, double t,
                     double fallback);
size_t wam_keys_expression(const double *ats, const double *values, const uint8_t *eases, size_t count,
                           const char *var, double fallback, uint8_t *out, size_t capacity);

/* The export's crop/flip/rotate/fit as a 2D transform of a player's default picture. */
bool wam_effect_view(double src_w, double src_h, double view_w, double view_h, const int32_t *crop,
                     int32_t rotation_cdeg, bool flip_h, bool flip_v, double *matrix, double *mask, double *size);

/* Three-point editing: marks < 0 are unset. On success returns 0 and writes source in, source out,
 * timeline at, duration and speed (64ths) to out[5]; otherwise a WAM_THREE_POINT_* refusal. */
enum {
  WAM_THREE_POINT_BAD_INPUT = 1,
  WAM_THREE_POINT_EMPTY_RANGE = 2,
  WAM_THREE_POINT_FOUR_POINTS = 3,
  WAM_THREE_POINT_SOURCE_TOO_SHORT = 4,
  WAM_THREE_POINT_BEFORE_START = 5,
  WAM_THREE_POINT_SPEED_OUT_OF_RANGE = 6
};
int32_t wam_three_point(int64_t source_in, int64_t source_out, int64_t timeline_in, int64_t timeline_out,
                        int64_t source_duration, int64_t playhead, bool fit_to_fill, int64_t *out);

/* The timeline editor's undo history: undo (PAST) and redo (FUTURE) stacks of
 * snapshots, each a list of opaque chunks stored once by content and
 * reference counted. Chunk pointers are borrowed until the next call that
 * changes the history. */
typedef struct WamHistory WamHistory;
enum { WAM_HISTORY_PAST = 0, WAM_HISTORY_FUTURE = 1 };
WamHistory *wam_history_new(size_t depth, size_t max_bytes);
WamHistory *wam_history_clone(const WamHistory *history);
void wam_history_free(WamHistory *history);
/* Chunk i is the next lens[i] bytes of data; false (nothing pushed) unless they add up to data_len. */
bool wam_history_push(WamHistory *history, uint32_t stack, const uint8_t *data, size_t data_len, const size_t *lens,
                      size_t count);
size_t wam_history_top(const WamHistory *history, uint32_t stack);
bool wam_history_chunk(const WamHistory *history, uint32_t stack, size_t index, const uint8_t **data, size_t *len);
bool wam_history_pop(WamHistory *history, uint32_t stack);
void wam_history_clear(WamHistory *history, uint32_t stack);
/* Folds the newest `steps` undo steps into one, keeping the oldest. */
bool wam_history_contains_tag(const WamHistory *history, uint32_t stack, size_t steps, uint8_t tag);
bool wam_history_squash(WamHistory *history, size_t steps);
/* Drops the oldest undo steps until depth and max_bytes hold. */
void wam_history_trim(WamHistory *history);
size_t wam_history_len(const WamHistory *history, uint32_t stack);
/* Every distinct chunk counted once, plus each snapshot's id list. */
size_t wam_history_bytes(const WamHistory *history);

#ifdef __cplusplus
}
#endif
