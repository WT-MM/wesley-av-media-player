//! Bookkeeping for WAMKit's HTTP range-request reader, behind a C ABI.
//!
//! Two self-contained pieces, both fed hostile input (a server's headers and
//! bodies), so every length and range is validated and nothing panics:
//!
//! * [`parse_content_range`]: a strict `Content-Range: bytes F-L/T` parser.
//! * [`BlockCache`]: fixed-size blocks of one resource with LRU eviction under
//!   a hard byte cap, answering "copy what is cached" and "what to fetch next".
//!
//! The Objective-C++ reader (src/platform/macos/native_http_reader.mm) owns the
//! network, locking and timeouts; it holds its own mutex around every call.

use std::collections::HashMap;
use std::os::raw::c_char;

/// Largest resource accepted: 2^50 bytes (1 PiB). Larger totals are refused
/// as hostile rather than risk offset arithmetic near u64 overflow.
pub const MAXIMUM_RESOURCE_BYTES: u64 = 1 << 50;

/// A parsed `bytes first-last/total` range. `last` is inclusive.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ContentRange {
    pub first: u64,
    pub last: u64,
    pub total: u64,
}

fn parse_decimal(digits: &[u8]) -> Option<u64> {
    // No sign, no whitespace, no leading '+', at most 16 digits (< 2^53).
    if digits.is_empty() || digits.len() > 16 || !digits.iter().all(u8::is_ascii_digit) {
        return None;
    }
    digits.iter().try_fold(0u64, |value, digit| {
        value.checked_mul(10)?.checked_add(u64::from(digit - b'0'))
    })
}

/// Parses a `Content-Range` value. Only the satisfied form with a known total
/// is accepted; `*` totals, unsatisfied ranges and any malformation are None.
pub fn parse_content_range(value: &[u8]) -> Option<ContentRange> {
    let rest = value.strip_prefix(b"bytes ")?;
    let dash = rest.iter().position(|&b| b == b'-')?;
    let slash = rest.iter().position(|&b| b == b'/')?;
    if slash < dash {
        return None;
    }
    let first = parse_decimal(&rest[..dash])?;
    let last = parse_decimal(&rest[dash + 1..slash])?;
    let total = parse_decimal(&rest[slash + 1..])?;
    if first > last || last >= total || total > MAXIMUM_RESOURCE_BYTES {
        return None;
    }
    Some(ContentRange { first, last, total })
}

/// Fixed-size blocks of one resource, at most `max_bytes` resident.
pub struct BlockCache {
    total: u64,
    block: u64,
    max_bytes: u64,
    resident: u64,
    tick: u64,
    blocks: HashMap<u64, (Vec<u8>, u64)>,
}

impl BlockCache {
    /// None for a zero or oversized total, a zero block size, or a cap below
    /// one block (the cache must be able to hold what one read needs).
    pub fn new(total: u64, block: u32, max_bytes: u64) -> Option<Self> {
        let block = u64::from(block);
        if total == 0 || total > MAXIMUM_RESOURCE_BYTES || block == 0 || max_bytes < block {
            return None;
        }
        Some(Self {
            total,
            block,
            max_bytes,
            resident: 0,
            tick: 0,
            blocks: HashMap::new(),
        })
    }

    pub fn total(&self) -> u64 {
        self.total
    }

    pub fn resident_bytes(&self) -> u64 {
        self.resident
    }

    fn expected_len(&self, index: u64) -> u64 {
        let start = index * self.block;
        self.block.min(self.total - start)
    }

    fn index_count(&self) -> u64 {
        self.total.div_ceil(self.block)
    }

    /// Copies the cached bytes at `offset` into `out`, stopping at the first
    /// uncached block or the end of the resource. Returns the count copied.
    pub fn read(&mut self, offset: u64, out: &mut [u8]) -> usize {
        let mut copied = 0usize;
        while copied < out.len() {
            let position = offset + copied as u64;
            if position >= self.total {
                break;
            }
            let index = position / self.block;
            self.tick += 1;
            let tick = self.tick;
            let Some((data, used)) = self.blocks.get_mut(&index) else {
                break;
            };
            *used = tick;
            let within = (position - index * self.block) as usize;
            let count = (data.len() - within).min(out.len() - copied);
            out[copied..copied + count].copy_from_slice(&data[within..within + count]);
            copied += count;
        }
        copied
    }

    /// The first uncached block-aligned range overlapping `[offset, offset +
    /// len)`, extended over following uncached blocks up to `max_span` bytes
    /// (read-ahead). None when everything requested is cached.
    pub fn missing(&self, offset: u64, len: u64, max_span: u64) -> Option<(u64, u64)> {
        if len == 0 || offset >= self.total {
            return None;
        }
        let end = offset.saturating_add(len).min(self.total);
        let first = offset / self.block;
        let last = (end - 1) / self.block;
        let start = (first..=last).find(|index| !self.blocks.contains_key(index))?;
        let span_blocks = (max_span / self.block).max(1);
        let mut stop = start;
        while stop + 1 < self.index_count()
            && stop + 1 - start < span_blocks
            && !self.blocks.contains_key(&(stop + 1))
        {
            stop += 1;
        }
        let begin = start * self.block;
        let finish = ((stop + 1) * self.block).min(self.total);
        Some((begin, finish - begin))
    }

    /// Stores a fetched span. It must start on a block boundary and hold whole
    /// blocks (the resource's final block may be short). Evicts least recently
    /// used blocks so residency never exceeds the cap; the span's own first
    /// block is never evicted by its own insertion. Returns false, storing
    /// nothing, for any misaligned, oversized or out-of-range span.
    pub fn insert(&mut self, offset: u64, data: &[u8]) -> bool {
        let len = data.len() as u64;
        if len == 0
            || !offset.is_multiple_of(self.block)
            || offset >= self.total
            || len > self.total - offset
        {
            return false;
        }
        let end = offset + len;
        if end != self.total && !len.is_multiple_of(self.block) {
            return false;
        }
        let first = offset / self.block;
        for (n, chunk) in data.chunks(self.block as usize).enumerate() {
            let index = first + n as u64;
            if chunk.len() as u64 != self.expected_len(index) {
                return false;
            }
            if let Some((old, _)) = self.blocks.remove(&index) {
                self.resident -= old.len() as u64;
            }
            while self.resident + chunk.len() as u64 > self.max_bytes {
                let victim = self
                    .blocks
                    .iter()
                    .filter(|(k, _)| **k != first)
                    .min_by_key(|(_, (_, used))| *used)
                    .map(|(k, _)| *k);
                let Some(victim) = victim else { return true };
                if let Some((old, _)) = self.blocks.remove(&victim) {
                    self.resident -= old.len() as u64;
                }
            }
            self.tick += 1;
            self.resident += chunk.len() as u64;
            self.blocks.insert(index, (chunk.to_vec(), self.tick));
        }
        true
    }
}

// ---- C ABI (see src/wamkit/rust/wamnet.h) ----

/// # Safety
/// `value` must point to `len` readable bytes; the outputs must be writable.
#[no_mangle]
pub unsafe extern "C" fn wamnet_parse_content_range(
    value: *const c_char,
    len: usize,
    first: *mut u64,
    last: *mut u64,
    total: *mut u64,
) -> bool {
    if value.is_null() || first.is_null() || last.is_null() || total.is_null() {
        return false;
    }
    let bytes = std::slice::from_raw_parts(value.cast::<u8>(), len);
    match parse_content_range(bytes) {
        Some(range) => {
            *first = range.first;
            *last = range.last;
            *total = range.total;
            true
        }
        None => false,
    }
}

#[no_mangle]
pub extern "C" fn wamnet_cache_new(total: u64, block: u32, max_bytes: u64) -> *mut BlockCache {
    BlockCache::new(total, block, max_bytes)
        .map_or(std::ptr::null_mut(), |cache| Box::into_raw(Box::new(cache)))
}

/// # Safety
/// `cache` must come from `wamnet_cache_new` and not be used afterwards.
#[no_mangle]
pub unsafe extern "C" fn wamnet_cache_free(cache: *mut BlockCache) {
    if !cache.is_null() {
        drop(Box::from_raw(cache));
    }
}

/// # Safety
/// `cache` valid; `out` points to `len` writable bytes.
#[no_mangle]
pub unsafe extern "C" fn wamnet_cache_read(
    cache: *mut BlockCache,
    offset: u64,
    out: *mut u8,
    len: usize,
) -> usize {
    if cache.is_null() || (out.is_null() && len != 0) {
        return 0;
    }
    (*cache).read(offset, std::slice::from_raw_parts_mut(out, len))
}

/// # Safety
/// `cache` valid; outputs writable.
#[no_mangle]
pub unsafe extern "C" fn wamnet_cache_missing(
    cache: *const BlockCache,
    offset: u64,
    len: u64,
    max_span: u64,
    out_offset: *mut u64,
    out_len: *mut u64,
) -> bool {
    if cache.is_null() || out_offset.is_null() || out_len.is_null() {
        return false;
    }
    match (*cache).missing(offset, len, max_span) {
        Some((begin, span)) => {
            *out_offset = begin;
            *out_len = span;
            true
        }
        None => false,
    }
}

/// # Safety
/// `cache` valid; `data` points to `len` readable bytes.
#[no_mangle]
pub unsafe extern "C" fn wamnet_cache_insert(
    cache: *mut BlockCache,
    offset: u64,
    data: *const u8,
    len: usize,
) -> bool {
    if cache.is_null() || data.is_null() {
        return false;
    }
    (*cache).insert(offset, std::slice::from_raw_parts(data, len))
}

/// # Safety
/// `cache` valid.
#[no_mangle]
pub unsafe extern "C" fn wamnet_cache_resident_bytes(cache: *const BlockCache) -> u64 {
    if cache.is_null() {
        0
    } else {
        (*cache).resident_bytes()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn content_range_accepts_only_the_strict_form() {
        assert_eq!(
            parse_content_range(b"bytes 0-99/1000"),
            Some(ContentRange {
                first: 0,
                last: 99,
                total: 1000
            })
        );
        assert_eq!(
            parse_content_range(b"bytes 999-999/1000").map(|r| r.last),
            Some(999)
        );
        for bad in [
            &b"bytes 0-99/*"[..],
            b"bytes */1000",
            b"bytes 100-99/1000",
            b"bytes 0-1000/1000",
            b"bytes 0-99/0",
            b"bytes -1-99/1000",
            b"bytes +0-99/1000",
            b"bytes 0 -99/1000",
            b"items 0-99/1000",
            b"bytes 0-99/1000 ",
            b"bytes 0-99",
            b"bytes 99/0-1000",
            b"bytes 0-99/99999999999999999999",
            b"bytes 0-99/1125899906842625",
            b"",
        ] {
            assert_eq!(
                parse_content_range(bad),
                None,
                "{:?}",
                std::str::from_utf8(bad)
            );
        }
    }

    #[test]
    fn cache_reads_back_what_was_inserted_and_reports_holes() {
        let mut cache = BlockCache::new(10, 4, 64).unwrap();
        assert_eq!(cache.missing(0, 10, 4), Some((0, 4)));
        assert_eq!(cache.missing(0, 10, 100), Some((0, 10)));
        assert!(cache.insert(4, b"4567"));
        assert_eq!(
            cache.missing(0, 10, 100),
            Some((0, 4)),
            "read-ahead stops at a cached block"
        );
        assert!(cache.insert(0, b"0123"));
        assert_eq!(cache.missing(2, 4, 100), None);
        assert_eq!(cache.missing(2, 8, 100), Some((8, 2)));
        assert!(cache.insert(8, b"89"), "the final block may be short");
        let mut out = [0u8; 10];
        assert_eq!(cache.read(0, &mut out), 10);
        assert_eq!(&out, b"0123456789");
        let mut tail = [0u8; 8];
        assert_eq!(
            cache.read(6, &mut tail),
            4,
            "reads stop at the end of the resource"
        );
    }

    #[test]
    fn cache_refuses_hostile_spans() {
        let mut cache = BlockCache::new(10, 4, 64).unwrap();
        assert!(!cache.insert(1, b"1234"), "misaligned");
        assert!(!cache.insert(0, b"012"), "short non-final block");
        assert!(!cache.insert(8, b"890"), "past the end");
        assert!(!cache.insert(12, b"x"), "beyond the resource");
        assert!(!cache.insert(0, b""), "empty");
        assert!(!cache.insert(u64::MAX - 3, b"abcd"), "overflowing offset");
        assert_eq!(cache.resident_bytes(), 0);
        assert!(BlockCache::new(0, 4, 64).is_none());
        assert!(BlockCache::new(10, 0, 64).is_none());
        assert!(BlockCache::new(10, 8, 4).is_none(), "cap below one block");
        assert!(BlockCache::new(MAXIMUM_RESOURCE_BYTES + 1, 4, 64).is_none());
    }

    #[test]
    fn cache_never_exceeds_its_cap_and_evicts_least_recently_used() {
        let mut cache = BlockCache::new(64, 4, 8).unwrap();
        assert!(cache.insert(0, b"aaaa"));
        assert!(cache.insert(4, b"bbbb"));
        let mut one = [0u8; 1];
        assert_eq!(
            cache.read(0, &mut one),
            1,
            "touch block 0 so block 1 is older"
        );
        assert!(cache.insert(8, b"cccc"));
        assert_eq!(cache.resident_bytes(), 8);
        assert_eq!(cache.missing(4, 4, 4), Some((4, 4)), "block 1 was evicted");
        assert_eq!(cache.missing(0, 4, 4), None);
        assert!(
            cache.insert(16, b"ddddeeeeffff"),
            "a span larger than the cap keeps its first block"
        );
        assert!(cache.resident_bytes() <= 8);
        assert_eq!(cache.missing(16, 4, 4), None);
    }

    #[test]
    fn c_abi_round_trip() {
        unsafe {
            let (mut first, mut last, mut total) = (0, 0, 0);
            let value = b"bytes 4-7/10";
            assert!(wamnet_parse_content_range(
                value.as_ptr().cast(),
                value.len(),
                &mut first,
                &mut last,
                &mut total
            ));
            assert_eq!((first, last, total), (4, 7, 10));
            assert!(!wamnet_parse_content_range(
                std::ptr::null(),
                0,
                &mut first,
                &mut last,
                &mut total
            ));
            let cache = wamnet_cache_new(10, 4, 16);
            assert!(!cache.is_null());
            assert!(wamnet_cache_insert(cache, 4, b"4567".as_ptr(), 4));
            let mut out = [0u8; 4];
            assert_eq!(wamnet_cache_read(cache, 4, out.as_mut_ptr(), 4), 4);
            let (mut at, mut span) = (0, 0);
            assert!(wamnet_cache_missing(cache, 0, 10, 16, &mut at, &mut span));
            assert_eq!((at, span), (0, 4));
            assert_eq!(wamnet_cache_resident_bytes(cache), 4);
            wamnet_cache_free(cache);
            assert!(wamnet_cache_new(0, 4, 16).is_null());
        }
    }
}
