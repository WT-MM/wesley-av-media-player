/* The seam of the Matroska walk trial: CONTRACT.md says what each part means.
 * It exists so that Blood, today's C++ and new C++ can be compared by one
 * harness. It is not an interface of the app. */
#ifndef MKW_H
#define MKW_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 0 is never a verdict: a trapped Blood export returns 0. */
enum {
  MKW_TRAPPED = 0,
  MKW_OK = 1, /* init and enter: done. next: *out holds an event */
  MKW_END = 2,
  MKW_CANCELLED = 3,
  MKW_IO = 4, /* this and above are faults */
  MKW_INVALID = 5,
  MKW_LIMIT = 6
};

enum { MKW_CLUSTER_DATA = 0, MKW_SEGMENT_DATA = 1 }; /* scope of enter */
enum { MKW_BLOCK = 1, MKW_CLUSTER = 2 };             /* mkw_event.kind */
enum { MKW_LACE_NONE = 0, MKW_LACE_XIPH = 1, MKW_LACE_FIXED = 2, MKW_LACE_EBML = 3 };
enum { MKW_MAX_TRACKS = 64, MKW_MAX_FRAMES = 256, MKW_MAX_READ = 65536 };

/* mkw_event.flags */
enum {
  MKW_KEY = 1,
  MKW_SIMPLE = 2,
  MKW_INVISIBLE = 4,
  MKW_DISCARDABLE = 8,
  MKW_HAS_DURATION = 16,
  MKW_HAS_PADDING = 32,
  MKW_CODEC_STATE = 64,
  MKW_ADDITIONS = 128,
  MKW_UNKNOWN_SIZE = 256
};

typedef struct {
  uint64_t number;
  uint64_t max_frame_bytes; /* selected tracks only */
  uint32_t selected;
  uint32_t lacing_allowed;
} mkw_track;

typedef struct {
  uint64_t max_block_bytes; /* an encoded SimpleBlock, BlockGroup or Block */
  uint64_t max_codec_state_bytes;
  uint32_t max_elements; /* per Cluster */
  uint32_t max_frames;
  uint32_t max_references;
  uint32_t max_size_width; /* EBMLMaxSizeLength */
} mkw_limits;

typedef struct {
  uint64_t offset;
  uint64_t size;
} mkw_frame;

/* A field that does not apply is 0. */
typedef struct {
  uint32_t kind;
  uint32_t flags;
  uint64_t offset; /* of the SimpleBlock, BlockGroup or Cluster element */
  uint64_t track;
  uint64_t duration;
  int64_t discard_padding;
  uint64_t timestamp; /* MKW_CLUSTER */
  int32_t relative_time;
  uint32_t lacing;
  uint32_t references;
  uint32_t frame_count;
} mkw_event;

/* Bytes read, which may be fewer than asked; 0 or less when none could be. */
typedef int64_t (*mkw_read)(void* context, uint64_t offset, uint8_t* destination,
                            size_t size);
typedef int32_t (*mkw_cancelled)(void* context);

uint64_t mkw_state_size(void);
int32_t mkw_init(void* state, const mkw_limits* limits, const mkw_track* tracks,
                 size_t track_count, mkw_read read, mkw_cancelled cancelled,
                 void* context, uint64_t size);
int32_t mkw_enter(void* state, uint32_t scope, uint64_t offset, uint64_t size);
int32_t mkw_next(void* state, mkw_event* out, mkw_frame* frames, size_t capacity);

#ifdef __cplusplus
}
#endif
#endif
