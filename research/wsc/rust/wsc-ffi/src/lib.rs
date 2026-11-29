//! C ABI for the WSC research codec, so the recorder (Swift/ObjC) could link it as a static or
//! dynamic library. This is the only crate in the workspace that contains `unsafe` code: it is
//! confined to turning raw C pointers into slices. All codec logic lives in the `wsc` crate,
//! which is `#![forbid(unsafe_code)]`. Header: `include/wsc.h`.
//!
//! Ownership: buffers returned by `wsc_encoder_*` are owned by the encoder and valid until the next
//! call on that encoder. Every entry point catches panics, so none unwinds into C.
#![deny(unsafe_op_in_unsafe_fn)]
#![allow(clippy::missing_safety_doc)] // documented in include/wsc.h

use std::ffi::{c_char, CString};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;

use wsc::{Decoder, Encoder, EncoderConfig, StreamInfo};

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct WscStreamInfo {
    pub width: u32,
    pub height: u32,
    pub channels: u32,
    pub fps_num: u32,
    pub fps_den: u32,
    pub keyint: u32,
    pub tile_log2: u32,
    /// 1 or 2 (0 = default, currently 2)
    pub version: u32,
    /// v2 only: 0 = lossless; d > 0 allows near-lossless tiles with error <= d
    pub near_delta: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct WscEncoderConfig {
    pub slices: u32,
    pub threads: u32,
    pub palette_max: u32,
    pub motion_search: u32,
}

pub struct WscEncoder {
    enc: Encoder,
    out: Vec<u8>,
}

pub struct WscDecoder {
    dec: Decoder,
    err: CString,
}

fn to_info(i: &WscStreamInfo) -> StreamInfo {
    StreamInfo {
        width: i.width,
        height: i.height,
        channels: i.channels,
        fps_num: i.fps_num,
        fps_den: i.fps_den,
        keyint: i.keyint,
        tile_log2: i.tile_log2,
        version: if i.version == 0 { wsc::VERSION } else { i.version as u16 },
        near_delta: i.near_delta,
    }
}

/// Safety: `p` must be null or valid for `n` bytes.
unsafe fn bytes<'a>(p: *const u8, n: usize) -> Option<&'a [u8]> {
    if p.is_null() {
        return if n == 0 { Some(&[]) } else { None };
    }
    // SAFETY: caller guarantees p is valid for n bytes for the duration of the call.
    Some(unsafe { std::slice::from_raw_parts(p, n) })
}

/// Fills `*info` with the defaults (16x16 tiles, keyint 120, 30/1 fps, 3 channels).
#[no_mangle]
pub unsafe extern "C" fn wsc_stream_info_default(info: *mut WscStreamInfo) {
    let d = StreamInfo::default();
    if let Some(i) = unsafe { info.as_mut() } {
        *i = WscStreamInfo {
            width: d.width,
            height: d.height,
            channels: d.channels,
            fps_num: d.fps_num,
            fps_den: d.fps_den,
            keyint: d.keyint,
            tile_log2: d.tile_log2,
            version: u32::from(d.version),
            near_delta: d.near_delta,
        };
    }
}

#[no_mangle]
pub unsafe extern "C" fn wsc_encoder_config_default(cfg: *mut WscEncoderConfig) {
    let d = EncoderConfig::default();
    if let Some(c) = unsafe { cfg.as_mut() } {
        *c = WscEncoderConfig {
            slices: d.slices,
            threads: d.threads,
            palette_max: d.palette_max,
            motion_search: u32::from(d.motion_search),
        };
    }
}

/// Returns null on invalid parameters.
#[no_mangle]
pub unsafe extern "C" fn wsc_encoder_new(info: *const WscStreamInfo, cfg: *const WscEncoderConfig) -> *mut WscEncoder {
    let (Some(info), Some(cfg)) = (unsafe { info.as_ref() }, unsafe { cfg.as_ref() }) else {
        return ptr::null_mut();
    };
    let (info, cfg) = (to_info(info), *cfg);
    let r = catch_unwind(move || {
        let c = EncoderConfig {
            slices: cfg.slices,
            threads: cfg.threads,
            palette_max: cfg.palette_max,
            motion_search: cfg.motion_search != 0,
            ..EncoderConfig::default()
        };
        Encoder::new(info, c).ok()
    });
    match r {
        Ok(Some(enc)) => Box::into_raw(Box::new(WscEncoder { enc, out: Vec::new() })),
        _ => ptr::null_mut(),
    }
}

#[no_mangle]
pub unsafe extern "C" fn wsc_encoder_free(e: *mut WscEncoder) {
    if !e.is_null() {
        // SAFETY: e came from wsc_encoder_new and is freed once.
        drop(unsafe { Box::from_raw(e) });
    }
}

/// The 32-byte file header.
#[no_mangle]
pub unsafe extern "C" fn wsc_encoder_header(e: *mut WscEncoder, out_len: *mut usize) -> *const u8 {
    let Some(e) = (unsafe { e.as_mut() }) else { return ptr::null() };
    e.out = e.enc.header();
    if let Some(l) = unsafe { out_len.as_mut() } {
        *l = e.out.len();
    }
    e.out.as_ptr()
}

/// Encode one frame (width*height*channels bytes). Returns the frame record, or null on error.
#[no_mangle]
pub unsafe extern "C" fn wsc_encoder_encode(
    e: *mut WscEncoder,
    pixels: *const u8,
    len: usize,
    force_key: i32,
    out_len: *mut usize,
) -> *const u8 {
    let (Some(e), Some(px)) = (unsafe { e.as_mut() }, unsafe { bytes(pixels, len) }) else {
        return ptr::null();
    };
    let r = catch_unwind(AssertUnwindSafe(|| {
        e.out.clear();
        e.enc.encode(px, &mut e.out, force_key != 0).is_ok()
    }));
    if !matches!(r, Ok(true)) {
        return ptr::null();
    }
    if let Some(l) = unsafe { out_len.as_mut() } {
        *l = e.out.len();
    }
    e.out.as_ptr()
}

/// Seek index + trailer (append after the last frame).
#[no_mangle]
pub unsafe extern "C" fn wsc_encoder_finish(e: *mut WscEncoder, out_len: *mut usize) -> *const u8 {
    let Some(e) = (unsafe { e.as_mut() }) else { return ptr::null() };
    e.out = e.enc.finish();
    if let Some(l) = unsafe { out_len.as_mut() } {
        *l = e.out.len();
    }
    e.out.as_ptr()
}

#[no_mangle]
pub extern "C" fn wsc_decoder_new() -> *mut WscDecoder {
    Box::into_raw(Box::new(WscDecoder { dec: Decoder::new(), err: CString::default() }))
}

#[no_mangle]
pub unsafe extern "C" fn wsc_decoder_free(d: *mut WscDecoder) {
    if !d.is_null() {
        // SAFETY: d came from wsc_decoder_new and is freed once.
        drop(unsafe { Box::from_raw(d) });
    }
}

fn set_err(d: &mut WscDecoder, m: &str) -> i32 {
    d.err = CString::new(m).unwrap_or_default();
    -1
}

/// Parse the 32-byte file header. 0 on success, -1 on error (see wsc_decoder_error).
#[no_mangle]
pub unsafe extern "C" fn wsc_decoder_open(
    d: *mut WscDecoder,
    data: *const u8,
    len: usize,
    info: *mut WscStreamInfo,
) -> i32 {
    let Some(d) = (unsafe { d.as_mut() }) else { return -1 };
    let Some(buf) = (unsafe { bytes(data, len) }) else { return set_err(d, "null buffer") };
    match catch_unwind(AssertUnwindSafe(|| d.dec.open(buf))) {
        Ok(Ok(())) => {
            if let Some(i) = unsafe { info.as_mut() } {
                let s = d.dec.info();
                *i = WscStreamInfo {
                    width: s.width,
                    height: s.height,
                    channels: s.channels,
                    fps_num: s.fps_num,
                    fps_den: s.fps_den,
                    keyint: s.keyint,
                    tile_log2: s.tile_log2,
                    version: u32::from(s.version),
                    near_delta: s.near_delta,
                };
            }
            0
        }
        Ok(Err(e)) => set_err(d, e.0),
        Err(_) => set_err(d, "internal panic"),
    }
}

/// Payload size of the frame record starting at `data` (needs FRAME_HEADER_SIZE=20 bytes).
/// Returns 0 and fills *payload/*is_key, or -1 if this is not a frame record (e.g. the index).
#[no_mangle]
pub unsafe extern "C" fn wsc_frame_header(data: *const u8, len: usize, payload: *mut u32, is_key: *mut i32) -> i32 {
    let Some(buf) = (unsafe { bytes(data, len) }) else { return -1 };
    match wsc::frame_header(buf) {
        Some(h) => {
            if let Some(p) = unsafe { payload.as_mut() } {
                *p = h.payload;
            }
            if let Some(k) = unsafe { is_key.as_mut() } {
                *k = i32::from(h.key);
            }
            0
        }
        None => -1,
    }
}

/// Decode one complete frame record into `out` (width*height*channels bytes). 0 ok, -1 error.
#[no_mangle]
pub unsafe extern "C" fn wsc_decoder_decode(
    d: *mut WscDecoder,
    rec: *const u8,
    len: usize,
    out: *mut u8,
    out_len: usize,
    threads: u32,
) -> i32 {
    let Some(d) = (unsafe { d.as_mut() }) else { return -1 };
    let Some(rec) = (unsafe { bytes(rec, len) }) else { return set_err(d, "null buffer") };
    if out.is_null() {
        return set_err(d, "null output");
    }
    // SAFETY: caller guarantees out is valid for out_len bytes and not aliased by rec.
    let out = unsafe { std::slice::from_raw_parts_mut(out, out_len) };
    match catch_unwind(AssertUnwindSafe(|| d.dec.decode(rec, out, threads as usize))) {
        Ok(Ok(())) => 0,
        Ok(Err(e)) => set_err(d, e.0),
        Err(_) => set_err(d, "internal panic"),
    }
}

/// Forget the reference frame (after seeking); the next frame must be a keyframe.
#[no_mangle]
pub unsafe extern "C" fn wsc_decoder_reset(d: *mut WscDecoder) {
    if let Some(d) = unsafe { d.as_mut() } {
        d.dec.reset();
    }
}

/// Last error message (owned by the decoder; valid until the next call). Never null.
#[no_mangle]
pub unsafe extern "C" fn wsc_decoder_error(d: *const WscDecoder) -> *const c_char {
    match unsafe { d.as_ref() } {
        Some(d) => d.err.as_ptr(),
        None => c"null decoder".as_ptr(),
    }
}
