//! The timeline editor's undo history: two stacks of snapshots (undo and
//! redo) over one content-addressed chunk store.
//!
//! A snapshot is a list of chunks, opaque bytes the C++ side encodes (one
//! for the project header, one per track header, one per run of clips; see
//! src/editor/timeline.cpp). Equal chunks are stored once and reference
//! counted, so a step that changed one run of clips costs that run's bytes
//! and a list of ids, not the whole project. Dedup compares whole contents
//! (a hash map keyed by the bytes), so a hash collision can never alias two
//! different chunks.
#![forbid(unsafe_code)]

use std::collections::{HashMap, VecDeque};
use std::sync::Arc;

/// The undo stack (states before each edit, newest last).
pub const PAST: usize = 0;
/// The redo stack (states undone, most recently undone last).
pub const FUTURE: usize = 1;

/// What a stored chunk costs beyond its bytes: its two map entries, the
/// shared allocation's header and allocator rounding, roughly.
pub const CHUNK_OVERHEAD: usize = 64;
/// What a snapshot costs beyond its ids.
pub const SNAPSHOT_OVERHEAD: usize = 32;

#[derive(Clone)]
struct Chunk {
    data: Arc<[u8]>,
    refs: usize,
}

#[derive(Clone)]
pub struct History {
    chunks: HashMap<u64, Chunk>,
    ids: HashMap<Arc<[u8]>, u64>,
    next_id: u64,
    stacks: [VecDeque<Vec<u64>>; 2],
    bytes: usize,
    depth: usize,
    max_bytes: usize,
}

impl History {
    /// At most `depth` undo steps and, past the newest one, `max_bytes`;
    /// [`History::trim`] drops the oldest steps to fit.
    pub fn new(depth: usize, max_bytes: usize) -> Self {
        History {
            chunks: HashMap::new(),
            ids: HashMap::new(),
            next_id: 1,
            stacks: [VecDeque::new(), VecDeque::new()],
            bytes: 0,
            depth,
            max_bytes,
        }
    }

    fn intern(&mut self, data: &[u8]) -> u64 {
        if let Some(&id) = self.ids.get(data) {
            if let Some(chunk) = self.chunks.get_mut(&id) {
                chunk.refs += 1;
            }
            return id;
        }
        let id = self.next_id;
        self.next_id += 1;
        let data: Arc<[u8]> = Arc::from(data);
        self.bytes += data.len() + CHUNK_OVERHEAD;
        self.ids.insert(Arc::clone(&data), id);
        self.chunks.insert(id, Chunk { data, refs: 1 });
        id
    }

    fn release(&mut self, id: u64) {
        let Some(chunk) = self.chunks.get_mut(&id) else {
            return;
        };
        chunk.refs -= 1;
        if chunk.refs == 0 {
            if let Some(chunk) = self.chunks.remove(&id) {
                self.ids.remove(&chunk.data);
                self.bytes -= chunk.data.len() + CHUNK_OVERHEAD;
            }
        }
    }

    fn drop_snapshot(&mut self, snapshot: Vec<u64>) {
        self.bytes -= SNAPSHOT_OVERHEAD + 8 * snapshot.len();
        for id in snapshot {
            self.release(id);
        }
    }

    /// Pushes a snapshot of these chunks on `stack` (PAST or FUTURE).
    pub fn push<'a>(&mut self, stack: usize, chunks: impl IntoIterator<Item = &'a [u8]>) {
        let snapshot: Vec<u64> = chunks.into_iter().map(|c| self.intern(c)).collect();
        self.bytes += SNAPSHOT_OVERHEAD + 8 * snapshot.len();
        self.stacks[stack & 1].push_back(snapshot);
    }

    /// The chunks of the top snapshot on `stack`, empty when there is none.
    pub fn top(&self, stack: usize) -> impl Iterator<Item = &[u8]> {
        self.stacks[stack & 1]
            .back()
            .into_iter()
            .flatten()
            .filter_map(|id| self.chunks.get(id).map(|c| &*c.data))
    }

    /// Chunk `index` of the top snapshot on `stack`.
    pub fn top_chunk(&self, stack: usize, index: usize) -> Option<&[u8]> {
        let id = self.stacks[stack & 1].back()?.get(index)?;
        self.chunks.get(id).map(|c| &*c.data)
    }

    pub fn top_len(&self, stack: usize) -> usize {
        self.stacks[stack & 1].back().map_or(0, Vec::len)
    }

    pub fn contains_tag(&self, stack: usize, steps: usize, tag: u8) -> bool {
        self.stacks[stack & 1]
            .iter()
            .rev()
            .take(steps)
            .any(|record| {
                record
                    .first()
                    .and_then(|id| self.chunks.get(id))
                    .is_some_and(|c| c.data.as_ref() == [tag])
            })
    }

    /// Drops the top snapshot on `stack`; false when there is none.
    pub fn pop(&mut self, stack: usize) -> bool {
        match self.stacks[stack & 1].pop_back() {
            Some(snapshot) => {
                self.drop_snapshot(snapshot);
                true
            }
            None => false,
        }
    }

    pub fn clear(&mut self, stack: usize) {
        while self.pop(stack) {}
    }

    /// Folds the newest `steps` undo steps into one: keeps the oldest of
    /// them (the state before the first edit). False if fewer exist.
    pub fn squash(&mut self, steps: usize) -> bool {
        let past = &mut self.stacks[PAST];
        if steps == 0 || steps > past.len() {
            return false;
        }
        let folded: Vec<Vec<u64>> = past.drain(past.len() - steps + 1..).collect();
        for snapshot in folded {
            self.drop_snapshot(snapshot);
        }
        true
    }

    /// Drops the oldest undo steps until at most `depth` remain and the
    /// store fits in `max_bytes` (or no undo step is left).
    pub fn trim(&mut self) {
        while !self.stacks[PAST].is_empty()
            && (self.stacks[PAST].len() > self.depth || self.bytes > self.max_bytes)
        {
            if let Some(oldest) = self.stacks[PAST].pop_front() {
                self.drop_snapshot(oldest);
            }
        }
    }

    pub fn len(&self, stack: usize) -> usize {
        self.stacks[stack & 1].len()
    }

    pub fn is_empty(&self) -> bool {
        self.stacks.iter().all(VecDeque::is_empty)
    }

    /// The memory the store holds: every distinct chunk once, plus each
    /// snapshot's id list.
    pub fn bytes(&self) -> usize {
        self.bytes
    }

    /// Distinct chunks stored.
    pub fn chunks(&self) -> usize {
        self.chunks.len()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn snap(h: &History, stack: usize) -> Vec<Vec<u8>> {
        h.top(stack).map(<[u8]>::to_vec).collect()
    }

    #[test]
    fn equal_chunks_are_stored_once_and_counted_once() {
        let mut h = History::new(10, usize::MAX);
        h.push(PAST, [&b"header"[..], b"track-a", b"track-b"]);
        let one = h.bytes();
        assert_eq!(h.chunks(), 3);
        assert_eq!(one, 3 * CHUNK_OVERHEAD + 6 + 7 + 7 + SNAPSHOT_OVERHEAD + 24);
        // Only track-b changed: one new chunk and a second id list.
        h.push(PAST, [&b"header"[..], b"track-a", b"track-B2"]);
        assert_eq!(h.chunks(), 4);
        assert_eq!(h.bytes(), one + CHUNK_OVERHEAD + 8 + SNAPSHOT_OVERHEAD + 24);
        // A chunk repeated inside one snapshot is still one chunk.
        h.push(FUTURE, [&b"track-a"[..], b"track-a"]);
        assert_eq!(h.chunks(), 4);
        assert_eq!(snap(&h, FUTURE), vec![b"track-a".to_vec(); 2]);
    }

    #[test]
    fn a_chunk_lives_while_any_snapshot_refers_to_it() {
        let mut h = History::new(10, usize::MAX);
        h.push(PAST, [&b"x"[..], b"shared"]);
        h.push(FUTURE, [&b"y"[..], b"shared"]);
        assert!(h.pop(PAST));
        assert_eq!(h.chunks(), 2); // "x" gone, "shared" kept by FUTURE
        assert_eq!(h.top_chunk(FUTURE, 1), Some(&b"shared"[..]));
        assert_eq!(h.top_chunk(FUTURE, 2), None);
        assert!(h.pop(FUTURE));
        assert!(!h.pop(FUTURE));
        assert_eq!((h.chunks(), h.bytes()), (0, 0));
        assert!(h.is_empty());
    }

    #[test]
    fn trim_evicts_the_oldest_by_depth_and_by_bytes() {
        let mut h = History::new(3, usize::MAX);
        for i in 0..5u8 {
            h.push(PAST, [&[i][..]]);
            h.trim();
        }
        assert_eq!(h.len(PAST), 3);
        assert_eq!(snap(&h, PAST), vec![vec![4]]);
        h.clear(PAST);
        assert_eq!(h.bytes(), 0);
        // Bytes: each step is one distinct 1000-byte chunk.
        let step = 1000 + CHUNK_OVERHEAD + SNAPSHOT_OVERHEAD + 8;
        let mut h = History::new(100, 3 * step);
        for i in 0..6u8 {
            h.push(PAST, [&vec![i; 1000][..]]);
            h.trim();
        }
        assert_eq!(h.len(PAST), 3);
        assert_eq!(h.bytes(), 3 * step);
        // The newest three survive, oldest first.
        let mut newest = Vec::new();
        while let Some(c) = h.top_chunk(PAST, 0) {
            newest.push(c[0]);
            h.pop(PAST);
        }
        assert_eq!(newest, [5, 4, 3]);
    }

    #[test]
    fn squash_keeps_the_oldest_of_the_folded_steps() {
        let mut h = History::new(10, usize::MAX);
        for i in 0..4u8 {
            h.push(PAST, [&[i][..]]);
        }
        assert!(!h.squash(0) && !h.squash(5));
        assert!(h.squash(3));
        assert_eq!(h.len(PAST), 2);
        assert_eq!(snap(&h, PAST), vec![vec![1]]);
        assert!(h.squash(1)); // a no-op fold
        assert_eq!(h.len(PAST), 2);
    }

    #[test]
    fn byte_accounting_matches_a_recount_under_random_use() {
        let mut state = 0x2545_f491_u32;
        let mut next = || {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            state
        };
        let mut h = History::new(8, 4000);
        for _ in 0..3000 {
            let n = (next() % 4) as usize;
            let chunks: Vec<Vec<u8>> = (0..n)
                .map(|_| vec![(next() % 6) as u8; (next() % 300) as usize])
                .collect();
            match next() % 6 {
                0 | 1 => {
                    h.push(PAST, chunks.iter().map(Vec::as_slice));
                    h.trim();
                }
                2 => h.push(FUTURE, chunks.iter().map(Vec::as_slice)),
                3 => {
                    h.pop((next() % 2) as usize);
                }
                4 => {
                    h.squash((next() % 3) as usize);
                }
                _ => h.clear(FUTURE),
            }
            // Recount from scratch: distinct chunks referenced by any
            // snapshot, once each, plus the id lists.
            let mut seen = std::collections::HashSet::new();
            let mut expect = 0;
            for stack in &h.stacks {
                for s in stack {
                    expect += SNAPSHOT_OVERHEAD + 8 * s.len();
                    for id in s {
                        if seen.insert(*id) {
                            expect += h.chunks[id].data.len() + CHUNK_OVERHEAD;
                        }
                    }
                }
            }
            assert_eq!(h.bytes(), expect);
            assert_eq!(h.chunks(), seen.len());
            assert!(h.len(PAST) <= 8);
        }
    }

    #[test]
    fn a_clone_is_independent() {
        let mut h = History::new(10, usize::MAX);
        h.push(PAST, [&b"a"[..]]);
        let mut c = h.clone();
        assert!(c.pop(PAST));
        assert_eq!(c.bytes(), 0);
        assert_eq!(snap(&h, PAST), vec![b"a".to_vec()]);
    }
}
