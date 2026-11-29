/* C ABI of the wamnet Rust crate (src/wamkit/rust/wamnet). Private to WAMKit:
   none of these symbols is exported from the framework. Not thread-safe; the
   caller serializes every call on one cache. */
#ifndef WAMNET_H
#define WAMNET_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct wamnet_cache wamnet_cache;
bool wamnet_parse_content_range(const char *value, size_t len, uint64_t *first, uint64_t *last, uint64_t *total);
wamnet_cache *wamnet_cache_new(uint64_t total, uint32_t block, uint64_t max_bytes);
void wamnet_cache_free(wamnet_cache *cache);
size_t wamnet_cache_read(wamnet_cache *cache, uint64_t offset, uint8_t *out, size_t len);
bool wamnet_cache_missing(const wamnet_cache *cache, uint64_t offset, uint64_t len, uint64_t max_span, uint64_t *out_offset, uint64_t *out_len);
bool wamnet_cache_insert(wamnet_cache *cache, uint64_t offset, const uint8_t *data, size_t len);
uint64_t wamnet_cache_resident_bytes(const wamnet_cache *cache);
#ifdef __cplusplus
}
#endif
#endif
