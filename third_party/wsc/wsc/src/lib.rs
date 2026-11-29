//! WSC — WAM Screen Codec (research). Lossless tile-based codec for 8-bit RGB/RGBA screen content.
//!
//! Bitstream version 1, bit-exact with the C++ reference in `research/wsc/src/wsc.cpp`
//! (cross-checked by `tests/cross_cpp.rs`). Format: `research/wsc/DESIGN.md`.
#![forbid(unsafe_code)]
// Index loops deliberately mirror the C++ reference line by line (bit-exactness is audited by
// comparing the two), so the iterator rewrite clippy suggests would hurt that more than it helps.
#![allow(clippy::needless_range_loop)]

mod common;
mod decoder;
mod encoder;
mod encoder_v2;
mod fastenc;

pub use common::{
    crc32, Error, Result, StreamInfo, FRAME_HEADER_SIZE, HEADER_SIZE, MAX_DIM, MAX_NEAR, MAX_PIXELS, VERSION,
};
pub use decoder::{decode_all, decode_all_with, frame_header, read_index, Decoder, FrameHeader};
pub use encoder::{Encoder, EncoderConfig, FrameStats};

/// Encode a whole sequence in memory (header + frames + index).
pub fn encode_all(info: StreamInfo, cfg: EncoderConfig, frames: &[Vec<u8>]) -> Result<Vec<u8>> {
    let mut e = Encoder::new(info, cfg)?;
    let mut o = e.header();
    for f in frames {
        e.encode(f, &mut o, false)?;
    }
    o.extend_from_slice(&e.finish());
    Ok(o)
}
pub mod region;
