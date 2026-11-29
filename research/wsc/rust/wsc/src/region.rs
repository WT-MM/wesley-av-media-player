//! Hybrid streams (bitstream v3): natural-content regions ("video in a window") are handed to a
//! platform video codec, everything else stays exact WSC. This module is the portable interface;
//! `wsc-vt` implements it with VideoToolbox HEVC. The core never links a platform codec.

/// One coded access unit of a region sub-stream.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct RegionAu {
    /// Random access point (decodable without earlier AUs of this slot). Carries `params`.
    pub idr: bool,
    /// Codec parameter sets (for HEVC: VPS, SPS, PPS), present on IDR AUs.
    pub params: Vec<Vec<u8>>,
    /// Coded data (for HEVC: 4-byte length-prefixed NAL units, no start codes).
    pub data: Vec<u8>,
}

/// A region rectangle in tile units (tile-aligned; clipped to the frame at the right/bottom).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct RegionRect {
    pub slot: u8,
    pub x: u16,
    pub y: u16,
    pub w: u16,
    pub h: u16,
}

/// Encoder side. Called from the encoding thread only, once per region per frame.
pub trait RegionEncoder: Send {
    /// Encode `pixels` (`w*h*channels`, packed, RGB(A) order) for `slot`. `idr` forces a random
    /// access point; the implementation (re)starts its session when `idr` is set or `w`/`h` differ
    /// from the previous call for that slot.
    #[allow(clippy::too_many_arguments)]
    fn encode(
        &mut self,
        slot: usize,
        w: usize,
        h: usize,
        channels: usize,
        pixels: &[u8],
        idr: bool,
        frame_no: u64,
    ) -> Result<RegionAu, String>;
    /// The region in `slot` ended; release its session.
    fn end(&mut self, slot: usize);
}

/// Decoder side: decode an AU into `out` (`w*h*channels`, packed, RGB(A) order).
pub trait RegionDecoder: Send {
    fn decode(
        &mut self,
        slot: usize,
        w: usize,
        h: usize,
        channels: usize,
        au: &RegionAu,
        out: &mut [u8],
    ) -> Result<(), String>;
    fn end(&mut self, slot: usize);
}
