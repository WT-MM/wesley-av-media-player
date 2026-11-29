//! Audio peaks: the minimum and maximum of each fixed-size bucket of mono
//! 16-bit samples, streamed so a caller can feed a decoder's output in
//! chunks of any size without holding the whole track.
#![forbid(unsafe_code)]

/// One bucket's extremes, each mapped from i16 to 0..=255 (128 is silence).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Peak {
    pub min: u8,
    pub max: u8,
}

/// Maps a sample to 0..=255, monotonically, with 0 -> 128.
pub fn level(sample: i16) -> u8 {
    ((i32::from(sample) + 32768) >> 8) as u8
}

/// Accumulates peaks over consecutive buckets of `samples_per_bucket`.
#[derive(Debug)]
pub struct PeakAccumulator {
    per_bucket: usize,
    filled: usize,
    min: i16,
    max: i16,
    out: Vec<Peak>,
    limit: usize,
}

impl PeakAccumulator {
    /// `samples_per_bucket` is clamped to at least 1. At most `limit`
    /// buckets are kept; samples past it are ignored (a bound on memory for
    /// a source far longer than its probe claimed).
    pub fn new(samples_per_bucket: usize, limit: usize) -> Self {
        Self {
            per_bucket: samples_per_bucket.max(1),
            filled: 0,
            min: i16::MAX,
            max: i16::MIN,
            out: Vec::new(),
            limit,
        }
    }

    pub fn push(&mut self, samples: &[i16]) {
        for &sample in samples {
            if self.out.len() >= self.limit {
                return;
            }
            self.min = self.min.min(sample);
            self.max = self.max.max(sample);
            self.filled += 1;
            if self.filled == self.per_bucket {
                self.flush();
            }
        }
    }

    /// Little-endian s16 bytes, as `ffmpeg -f s16le` writes them. A trailing
    /// odd byte is carried to the next call.
    pub fn push_bytes(&mut self, carry: &mut Option<u8>, bytes: &[u8]) {
        let mut rest = bytes;
        if let (Some(low), Some((&high, tail))) = (carry.take(), rest.split_first()) {
            self.push(&[i16::from_le_bytes([low, high])]);
            rest = tail;
        }
        let pairs = rest.chunks_exact(2);
        if let [odd] = pairs.remainder() {
            *carry = Some(*odd);
        }
        let samples: Vec<i16> = pairs.map(|p| i16::from_le_bytes([p[0], p[1]])).collect();
        self.push(&samples);
    }

    fn flush(&mut self) {
        if self.filled > 0 && self.out.len() < self.limit {
            self.out.push(Peak {
                min: level(self.min),
                max: level(self.max),
            });
        }
        self.filled = 0;
        self.min = i16::MAX;
        self.max = i16::MIN;
    }

    /// Ends the stream; a partial last bucket counts.
    pub fn finish(mut self) -> Vec<Peak> {
        self.flush();
        self.out
    }

    pub fn buckets(&self) -> usize {
        self.out.len()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn levels_are_monotonic_and_centred() {
        assert_eq!(level(i16::MIN), 0);
        assert_eq!(level(i16::MAX), 255);
        assert_eq!(level(0), 128);
        let mut previous = 0;
        for s in (i16::MIN..=i16::MAX).step_by(97) {
            assert!(level(s) >= previous);
            previous = level(s);
        }
    }

    #[test]
    fn buckets_hold_their_extremes() {
        let mut acc = PeakAccumulator::new(4, usize::MAX);
        acc.push(&[0, 100, -100, 5, 32767, 0]);
        let peaks = acc.finish();
        assert_eq!(peaks.len(), 2);
        assert_eq!(
            peaks[0],
            Peak {
                min: level(-100),
                max: level(100)
            }
        );
        assert_eq!(
            peaks[1],
            Peak {
                min: level(0),
                max: level(32767)
            }
        );
    }

    #[test]
    fn chunking_does_not_change_the_result() {
        // A deterministic pseudo-signal, fed whole and in odd-sized byte
        // chunks (split mid-sample) must give identical peaks.
        let mut state = 0x2545_f491_u32;
        let samples: Vec<i16> = (0..10_007)
            .map(|_| {
                state ^= state << 13;
                state ^= state >> 17;
                state ^= state << 5;
                state as i16
            })
            .collect();
        let bytes: Vec<u8> = samples.iter().flat_map(|s| s.to_le_bytes()).collect();
        let mut whole = PeakAccumulator::new(37, usize::MAX);
        whole.push(&samples);
        let whole = whole.finish();
        for chunk in [1, 3, 7, 64, 1001] {
            let mut acc = PeakAccumulator::new(37, usize::MAX);
            let mut carry = None;
            for piece in bytes.chunks(chunk) {
                acc.push_bytes(&mut carry, piece);
            }
            assert_eq!(acc.finish(), whole, "chunk size {chunk}");
        }
    }

    #[test]
    fn the_limit_bounds_memory() {
        let mut acc = PeakAccumulator::new(1, 10);
        acc.push(&[1; 100]);
        assert_eq!(acc.finish().len(), 10);
    }
}
