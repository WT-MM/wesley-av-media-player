//! The editor's derived-media cache (thumbnail strips, waveform peaks):
//! stable keys from what identifies a source's bytes, and least-recently-
//! used eviction under a byte budget.
#![forbid(unsafe_code)]

/// What a cached file was derived as. Part of the key, with the format
/// version, so a change to either never reads a stale entry.
pub const KIND_FILMSTRIP: u32 = 1;
pub const KIND_PEAKS: u32 = 2;
pub const FORMAT_VERSION: u32 = 1;

/// 64-bit FNV-1a over the path, size, modification time, kind and format
/// version. Not cryptographic: a collision costs a wrong thumbnail, and the
/// inputs are the user's own files.
pub fn key(path: &[u8], size: u64, mtime_ns: i64, kind: u32) -> u64 {
    const OFFSET: u64 = 0xcbf2_9ce4_8422_2325;
    const PRIME: u64 = 0x0000_0100_0000_01b3;
    let mut hash = OFFSET;
    let mut eat = |bytes: &[u8]| {
        for &b in bytes {
            hash ^= u64::from(b);
            hash = hash.wrapping_mul(PRIME);
        }
    };
    eat(&(path.len() as u64).to_le_bytes());
    eat(path);
    eat(&size.to_le_bytes());
    eat(&mtime_ns.to_le_bytes());
    eat(&kind.to_le_bytes());
    eat(&FORMAT_VERSION.to_le_bytes());
    hash
}

/// Marks entries to delete so the rest fit in `budget` bytes: least
/// recently used first (ties: larger first). Returns how many were marked.
pub fn evict(sizes: &[u64], last_used: &[i64], budget: u64, marks: &mut [bool]) -> usize {
    let n = sizes.len().min(last_used.len()).min(marks.len());
    marks.iter_mut().for_each(|m| *m = false);
    let mut total: u64 = sizes[..n].iter().fold(0u64, |a, &s| a.saturating_add(s));
    let mut order: Vec<usize> = (0..n).collect();
    order.sort_by(|&a, &b| {
        last_used[a]
            .cmp(&last_used[b])
            .then(sizes[b].cmp(&sizes[a]))
    });
    let mut marked = 0;
    for i in order {
        if total <= budget {
            break;
        }
        marks[i] = true;
        total -= sizes[i];
        marked += 1;
    }
    marked
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn keys_change_with_every_input() {
        let base = key(b"/a.mp4", 10, 5, KIND_PEAKS);
        assert_eq!(base, key(b"/a.mp4", 10, 5, KIND_PEAKS));
        assert_ne!(base, key(b"/b.mp4", 10, 5, KIND_PEAKS));
        assert_ne!(base, key(b"/a.mp4", 11, 5, KIND_PEAKS));
        assert_ne!(base, key(b"/a.mp4", 10, 6, KIND_PEAKS));
        assert_ne!(base, key(b"/a.mp4", 10, 5, KIND_FILMSTRIP));
        // Length-prefixed: no path/size ambiguity.
        assert_ne!(key(b"/a", 0x31, 0, 1), key(b"/a1", 0, 0, 1));
    }

    #[test]
    fn eviction_is_lru_and_stops_at_the_budget() {
        let sizes = [10, 10, 10, 10];
        let used = [4, 1, 3, 2];
        let mut marks = [false; 4];
        assert_eq!(evict(&sizes, &used, 25, &mut marks), 2);
        assert_eq!(marks, [false, true, false, true]);
        assert_eq!(evict(&sizes, &used, 100, &mut marks), 0);
        assert_eq!(marks, [false; 4]);
    }

    #[test]
    fn eviction_property_remaining_fits_and_is_most_recent() {
        let mut state = 0x9e37_79b9_u32;
        let mut next = || {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            state
        };
        for _ in 0..500 {
            let n = (next() % 20) as usize;
            let sizes: Vec<u64> = (0..n).map(|_| u64::from(next() % 100)).collect();
            let used: Vec<i64> = (0..n).map(|_| i64::from(next() % 50)).collect();
            let budget = u64::from(next() % 1000);
            let mut marks = vec![false; n];
            evict(&sizes, &used, budget, &mut marks);
            let kept: u64 = (0..n).filter(|&i| !marks[i]).map(|i| sizes[i]).sum();
            assert!(kept <= budget);
            // Nothing kept is older than something evicted.
            let newest_evicted = (0..n).filter(|&i| marks[i]).map(|i| used[i]).max();
            let oldest_kept = (0..n).filter(|&i| !marks[i]).map(|i| used[i]).min();
            if let (Some(e), Some(k)) = (newest_evicted, oldest_kept) {
                assert!(e <= k);
            }
        }
    }
}
