#ifndef WAMKIT_H
#define WAMKIT_H
#include <stdint.h>
#include "WAMCaption.h"
#include <stddef.h>
#if defined(__GNUC__)
#define WAM_EXPORT __attribute__((visibility("default")))
#else
#define WAM_EXPORT
#endif
#ifdef __cplusplus
extern "C" {
#endif

typedef struct wam_player *wam_player_t;
typedef uint64_t wam_request_id_t;
typedef uint32_t wam_status_t;
enum { WAM_OK = 0, WAM_INVALID_ARGUMENT = 1, WAM_WRONG_THREAD = 2,
       WAM_CLOSED = 3, WAM_BACKPRESSURE = 4, WAM_REFUSED = 5 };
typedef uint32_t wam_state_t;
enum { WAM_EMPTY = 0, WAM_PREPARING = 1, WAM_READY = 2, WAM_PLAYING = 3,
       WAM_PAUSED = 4, WAM_SEEKING = 5, WAM_ENDED = 6, WAM_STOPPING = 7,
       WAM_FAILED = 8, WAM_PLAYER_CLOSED = 9 };
typedef uint32_t wam_result_t;
enum { WAM_COMPLETED = 0, WAM_SUPERSEDED = 1, WAM_CANCELLED = 2,
       WAM_RESULT_FAILED = 3, WAM_QUARANTINED = 4 };
typedef uint32_t wam_event_kind_t;
enum { WAM_EVENT_STATE = 1, WAM_EVENT_RESULT = 2, WAM_EVENT_REFUSAL = 3,
       WAM_EVENT_METRICS = 4, WAM_EVENT_FIRST_FRAME = 5 };
typedef uint32_t wam_refusal_t;
enum { WAM_REASON_NONE = 0, WAM_REASON_UNSUPPORTED_SOURCE_SCHEME = 1,
       WAM_REASON_SOURCE_ACCESS_DENIED = 2, WAM_REASON_UNSUPPORTED_CONTAINER = 3,
       WAM_REASON_DECODER_STAGE_NOT_BUILT = 4, WAM_REASON_DECODER_UNAVAILABLE = 5,
       WAM_REASON_PRESENTATION_REQUIRES_MACOS14 = 6, WAM_REASON_PRESENTATION_UNAVAILABLE = 7,
       WAM_REASON_INVALID_TIME = 8, WAM_REASON_TIME_OVERFLOW = 9,
       WAM_REASON_SEEK_OUT_OF_RANGE = 10, WAM_REASON_SEEK_STALLED = 11,
       WAM_REASON_RATE_UNSUPPORTED = 12, WAM_REASON_INVALID_VOLUME = 13,
       WAM_REASON_SESSION_BUDGET_EXCEEDED = 14, WAM_REASON_RETIREMENT_CAPACITY_UNAVAILABLE = 15,
       WAM_REASON_AUDIO_OUTPUT_UNAVAILABLE = 16, WAM_REASON_INTERNAL_PROTOCOL_VIOLATION = 17,
       WAM_REASON_HE_AAC_SBR_DECODER_DELAY_UNPROVEN = 18,
       WAM_REASON_NATIVE_DETAIL = 255 };
typedef struct { int64_t value; int32_t timescale; uint32_t reserved; } wam_time_t;
typedef struct {
  uint32_t struct_size; wam_refusal_t code;
  char name[128]; char detail[768];
  uint32_t related_count; char related_names[8][128];
} wam_error_t;
typedef struct {
  uint32_t struct_size; uint32_t reserved;
  wam_state_t state; uint32_t requested_paused;
  uint64_t generation; uint64_t session_epoch;
  wam_time_t duration; wam_time_t first_pts;
  double display_seconds; double clock_rate;
  uint64_t drawn_frames; uint64_t audio_rendered_frames;
  uint32_t clock_valid; uint32_t retiring;
} wam_snapshot_t;
typedef struct {
  uint32_t struct_size; wam_event_kind_t kind;
  wam_request_id_t request_id; wam_result_t result; uint32_t reserved;
  wam_snapshot_t snapshot; wam_error_t error;
  wam_time_t requested_target; wam_time_t audio_presentation_start;
  wam_time_t decode_start; wam_time_t video_start; wam_time_t video_duration;
  uint32_t audio_absent; uint32_t video_absent;
} wam_event_t;
typedef struct {
  uint32_t struct_size; uint32_t abi_version;
  uint32_t avformat_stage; uint32_t avcodec_stage; uint32_t software_vp8;
  uint32_t compositor_metrics_available;
  uint32_t maximum_sessions; uint32_t charged_sessions;
  uint64_t maximum_session_surfaces; uint64_t maximum_session_surface_bytes;
  uint64_t maximum_process_surfaces; uint64_t maximum_process_surface_bytes;
} wam_capabilities_t;

typedef void (*wam_event_callback_t)(void *context, const wam_event_t *event);

/* Commands, snapshots, view access and handle ownership require AppKit main.
   Callbacks run asynchronously on main; callback commands execute next turn.
   Input strings are copied; callback payloads are borrowed for that call. */
WAM_EXPORT uint32_t wam_abi_version(void);
WAM_EXPORT wam_status_t wam_copy_capabilities(wam_capabilities_t *capabilities);
WAM_EXPORT const char *wam_refusal_name(wam_refusal_t code);
WAM_EXPORT wam_status_t wam_player_create(wam_player_t *out_player, wam_error_t *error);
WAM_EXPORT wam_status_t wam_player_retain(wam_player_t player);
WAM_EXPORT wam_status_t wam_player_release(wam_player_t player);
WAM_EXPORT wam_status_t wam_player_observe(wam_player_t player, wam_event_callback_t callback, void *context);
WAM_EXPORT wam_status_t wam_player_open_file(wam_player_t player, const char *absolute_utf8_path, wam_time_t initial_position, uint32_t paused, wam_request_id_t *request, wam_error_t *error);
WAM_EXPORT wam_status_t wam_player_set_paused(wam_player_t player, uint32_t paused, wam_request_id_t *request, wam_error_t *error);
WAM_EXPORT wam_status_t wam_player_seek(wam_player_t player, wam_time_t target, wam_request_id_t *request, wam_error_t *error);
WAM_EXPORT wam_status_t wam_player_set_volume(wam_player_t player, float gain, wam_request_id_t *request, wam_error_t *error);
WAM_EXPORT wam_status_t wam_player_set_muted(wam_player_t player, uint32_t muted, wam_request_id_t *request, wam_error_t *error);
WAM_EXPORT wam_status_t wam_player_set_rate(wam_player_t player, uint32_t units_per_64, uint32_t preserve_pitch, wam_request_id_t *request, wam_error_t *error);
WAM_EXPORT wam_status_t wam_player_stop(wam_player_t player, wam_request_id_t *request, wam_error_t *error);
WAM_EXPORT wam_status_t wam_player_close(wam_player_t player, wam_request_id_t *request, wam_error_t *error);
WAM_EXPORT wam_status_t wam_player_copy_snapshot(wam_player_t player, wam_snapshot_t *snapshot);
WAM_EXPORT wam_status_t wam_player_set_metrics_enabled(wam_player_t player, uint32_t enabled);
/* Borrowed NSView*. The player owns one presentation; the host owns placement. */
WAM_EXPORT void *wam_player_presentation_view(wam_player_t player);

/* ---- Additions in framework 1.1 (still ABI v1: new symbols and values only) ---- */

enum { WAM_EVENT_TRACKS = 6, WAM_EVENT_SUBTITLE = 7 };
enum { WAM_REASON_TRACK_UNAVAILABLE = 19, WAM_REASON_FRAME_UNAVAILABLE = 20 };

typedef uint32_t wam_track_kind_t;
enum { WAM_TRACK_AUDIO = 1, WAM_TRACK_SUBTITLE = 2 };
/* One selectable track of the current item. `id` is the container's own track
   identity (MP4 track_ID, Matroska TrackNumber), stable for the item; `item`
   is the request id of the open that listed it, so a stale id cannot select a
   track of a replacement item. Strings are UTF-8, NUL-terminated, truncated. */
typedef struct {
  uint32_t struct_size; wam_track_kind_t kind;
  uint64_t id; uint64_t item;
  uint32_t selected; uint32_t default_track; uint32_t forced; uint32_t bitmap;
  char language[16]; char label[256]; char codec[32];
} wam_track_t;
/* The track list is complete when the item's open completes (also announced
   by WAM_EVENT_TRACKS). Copies min(capacity, total) entries and sets *count
   to the total. Audio tracks are listed for MP4/MOV-family and Matroska/WebM
   files; subtitle tracks for MP4 tx3g and Matroska text, PGS and VobSub. */
WAM_EXPORT wam_status_t wam_player_copy_tracks(wam_player_t player, wam_track_t *tracks, uint32_t capacity, uint32_t *count);
/* Audio: reopens the item at the current position with that track (id 0
   returns to the container default); completes when the reopened item is
   prepared and the session reports that track, else fails TrackUnavailable.
   Subtitle: id 0 turns subtitles off; otherwise loads the track's cues off
   main and completes when they are ready. Cues then arrive as
   WAM_EVENT_SUBTITLE whenever what should be on screen changes. */
WAM_EXPORT wam_status_t wam_player_select_track(wam_player_t player, wam_track_kind_t kind, uint64_t item, uint64_t id, wam_request_id_t *request, wam_error_t *error);

/* What the selected subtitle track shows at the current position. Text cues
   carry UTF-8 `text`; bitmap cues carry geometry in canvas pixels and their
   pixels through wam_player_copy_subtitle_bitmap. */
typedef struct {
  uint32_t struct_size; uint32_t visible;
  uint64_t track; uint64_t serial;
  wam_time_t start; wam_time_t end;
  uint32_t bitmap; uint32_t text_truncated;
  uint32_t canvas_width; uint32_t canvas_height;
  int32_t x; int32_t y; uint32_t width; uint32_t height;
  char text[2048];
} wam_subtitle_t;
WAM_EXPORT wam_status_t wam_player_copy_subtitle(wam_player_t player, wam_subtitle_t *subtitle);
/* Copies the visible bitmap cue as width*height BGRA pixels, straight alpha
   (rows tightly packed). WAM_INVALID_ARGUMENT when nothing bitmap is visible
   or `pixel_capacity` is below width*height. */
WAM_EXPORT wam_status_t wam_player_copy_subtitle_bitmap(wam_player_t player, uint32_t *bgra, size_t pixel_capacity);

typedef struct {
  uint32_t struct_size; uint32_t exact;
  uint32_t width; uint32_t height;
  wam_time_t actual;
  double display_width; double display_height;
} wam_frame_info_t;
enum { WAM_FRAME_KEYFRAME = 1 };
/* Decodes one frame of a local file, independent of any player. Any thread;
   blocking and bounded, so call it off main. By default the frame presented
   at `at` (exact=1; Matroska and MPEG-TS decode forward from the preceding
   keyframe). WAM_FRAME_KEYFRAME instead returns the keyframe at or before
   `at` without decoding forward (exact=0). `actual` is the returned frame's
   presentation time when known. On success *image is a +1 CGImageRef the
   caller releases. Fails FrameUnavailable with a detail. */
WAM_EXPORT wam_status_t wam_copy_frame_image(const char *absolute_utf8_path, wam_time_t at, uint32_t flags, void **image, wam_frame_info_t *info, wam_error_t *error);

/* ---- Network playback (framework 1.1) ---- */

enum { WAM_EVENT_NETWORK = 8 };
enum { WAM_REASON_NETWORK_UNAVAILABLE = 21, WAM_REASON_NETWORK_TIMEOUT = 22,
       WAM_REASON_HTTP_STATUS = 23, WAM_REASON_RANGE_REQUESTS_UNSUPPORTED = 24,
       WAM_REASON_RESOURCE_CHANGED = 25, WAM_REASON_RESOURCE_TRUNCATED = 26,
       WAM_REASON_REDIRECT_REFUSED = 27, WAM_REASON_NETWORK_RESPONSE_INVALID = 28,
       WAM_REASON_TLS_CERTIFICATE_REFUSED = 29 };
/* Zero fields take the defaults: 15 s idle timeout per request, 32 MiB of
   buffered bytes. `credential_header` ("Name: value", e.g. an API key or
   "Authorization: Bearer ...") is copied on entry and, like credentials in
   the URL, sent only to the URL's own origin. */
typedef struct {
  uint32_t struct_size; uint32_t timeout_ms;
  uint64_t maximum_buffer_bytes;
  const char *credential_header;
} wam_network_options_t;
/* Opens a progressive http(s) file (MP4, Matroska/WebM, MPEG-TS) read with
   HTTP Range requests through a bounded cache. The server must support Range
   (RangeRequestsUnsupported otherwise); a resource whose length or validators
   (ETag, Last-Modified) change mid-play fails with ResourceChanged.
   Certificates get the system's full validation; a refused one fails with
   TlsCertificateRefused, its related name naming CertificateExpired,
   CertificateHostMismatch or CertificateUntrusted.
   Redirects stay on http(s) and are limited; URL credentials are sent only to
   their own origin; cookies are never sent. Otherwise exactly like
   wam_player_open_file; options may be NULL. HLS and DASH are not supported. */
WAM_EXPORT wam_status_t wam_player_open_url(wam_player_t player, const char *utf8_url, wam_time_t initial_position, uint32_t paused, const wam_network_options_t *options, wam_request_id_t *request, wam_error_t *error);
/* The current network source's state, announced by WAM_EVENT_NETWORK when
   buffering starts or stops. All zero for a local file. */
typedef struct {
  uint32_t struct_size; uint32_t buffering;
  uint64_t content_length; uint64_t buffered_bytes;
  uint64_t downloaded_bytes; uint64_t requests;
  int32_t last_http_status; uint32_t reserved;
} wam_network_status_t;
WAM_EXPORT wam_status_t wam_player_copy_network_status(wam_player_t player, wam_network_status_t *status);
#ifdef __cplusplus
}
#endif
#endif
