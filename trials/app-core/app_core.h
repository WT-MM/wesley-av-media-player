/* The seam of the app core trial: CONTRACT.md says what the messages mean and
 * schema.py how they are packed. It exists so that Blood, a direct C++ core and
 * today's controller can be judged by one harness. Not an interface of the app.
 *
 * Every call that returns a length returns the number of bytes plus one. 0: the
 * library trapped. APP_CORE_UNREADABLE: the event is no event. Less than that:
 * minus the bytes that did not fit, minus one. */
#ifndef APP_CORE_H
#define APP_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { APP_CORE_UNREADABLE = -1 };

uint64_t app_core_new(void); /* 0 on failure */
/* `event` is one Event, `into` gets a Vec<Effect>. */
int64_t app_core_send(uint64_t core, const uint8_t* event, size_t length, uint8_t* into, size_t room);
/* `into` gets a View. */
int64_t app_core_show(uint64_t core, uint8_t* into, size_t room);
int32_t app_core_free(uint64_t core); /* 1 if it was one */

#ifdef __cplusplus
}
#endif
#endif
