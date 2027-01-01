#ifndef WAM_TRANSLATION_H
#define WAM_TRANSLATION_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* libwam-translation: Apple's on-device Translation (macOS 26) behind a C ABI.
   Translation brings SwiftUI with it and is of no use before macOS 26, so the
   app opens this library when something is first translated. Strings are UTF-8 and
   borrowed for the call. All but prepare block: call them on a worker. */
enum { WAM_TRANSLATION_NO_ANSWER = -1, WAM_TRANSLATION_UNSUPPORTED = 0, WAM_TRANSLATION_NEEDS_DOWNLOAD = 1,
       WAM_TRANSLATION_READY = 2 };
typedef int32_t (*wam_translation_cancelled_v1)(void *context);
typedef void (*wam_translation_text_v1)(void *context, int32_t index, const char *utf8);

/* NO_ANSWER at once after `cancelled` has said so. */
int32_t wam_translation_readiness_v1(const char *from, const char *to,
    void *context, wam_translation_cancelled_v1 cancelled);
/* Gives the language of `text` as index 0, or nothing. */
void wam_translation_identify_v1(const char *text, void *context, wam_translation_text_v1);
/* Gives one text per index, or the reason for the failure as index -1. After
   `cancelled` has said so it returns at once and gives nothing. */
void wam_translation_translate_v1(const char *from, const char *to,
    const char *const *texts, int32_t count, void *context,
    wam_translation_cancelled_v1 cancelled, wam_translation_text_v1 text);
/* Main thread: shows Apple's own question about downloading the languages, as a
   sheet on the window of the NSView `view`. `done` is called once, on the main
   thread, whatever the answer. */
void wam_translation_prepare_v1(void *view, const char *from, const char *to,
    void *context, void (*done)(void *context));
#ifdef __cplusplus
}
#endif
#endif
