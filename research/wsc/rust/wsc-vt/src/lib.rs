//! VideoToolbox HEVC implementation of `wsc::region::{RegionEncoder, RegionDecoder}` for hybrid
//! (v3) WSC streams. macOS only.
//!
//! No crates are available offline (no objc2/core-foundation), and the APIs used here are plain C
//! (VideoToolbox, CoreMedia, CoreVideo, CoreFoundation), so this crate declares the few functions
//! and constants it needs by hand. All `unsafe` in the workspace outside `wsc-ffi` is in this
//! file, at that FFI boundary. Sessions are hardware-only (the encoder specification requires a
//! hardware encoder); if creation fails the caller falls back to pure WSC.
#![allow(non_upper_case_globals, non_snake_case, clippy::missing_safety_doc)]
#![deny(unsafe_op_in_unsafe_fn)]

use std::ffi::c_void;
use std::ptr;
use std::sync::Mutex;

use wsc::region::{RegionAu, RegionDecoder, RegionEncoder};

// ------------------------------------------------------------------ FFI declarations
type CFTypeRef = *const c_void;
type CFAllocatorRef = *const c_void;
type CFDictionaryRef = *const c_void;
type CFStringRef = *const c_void;
type CFNumberRef = *const c_void;
type CFBooleanRef = *const c_void;
type CFArrayRef = *const c_void;
type OSStatus = i32;
type CVPixelBufferRef = *mut c_void;
type CMSampleBufferRef = *mut c_void;
type CMBlockBufferRef = *mut c_void;
type CMFormatDescriptionRef = *mut c_void;
type VTCompressionSessionRef = *mut c_void;
type VTDecompressionSessionRef = *mut c_void;

#[repr(C)]
#[derive(Clone, Copy)]
struct CMTime {
    value: i64,
    timescale: i32,
    flags: u32,
    epoch: i64,
}
const CM_TIME_INVALID: CMTime = CMTime { value: 0, timescale: 0, flags: 0, epoch: 0 };
fn cm_time(value: i64, timescale: i32) -> CMTime {
    CMTime { value, timescale, flags: 1, epoch: 0 } // kCMTimeFlags_Valid
}

#[repr(C)]
struct CFDictionaryKeyCallBacks([u8; 48]);
#[repr(C)]
struct CFDictionaryValueCallBacks([u8; 40]);

#[repr(C)]
struct VTDecompressionOutputCallbackRecord {
    callback: extern "C" fn(*mut c_void, *mut c_void, OSStatus, u32, CVPixelBufferRef, CMTime, CMTime),
    refcon: *mut c_void,
}

#[link(name = "CoreFoundation", kind = "framework")]
extern "C" {
    static kCFAllocatorNull: CFAllocatorRef;
    static kCFBooleanTrue: CFBooleanRef;
    static kCFBooleanFalse: CFBooleanRef;
    static kCFTypeDictionaryKeyCallBacks: CFDictionaryKeyCallBacks;
    static kCFTypeDictionaryValueCallBacks: CFDictionaryValueCallBacks;
    fn CFRelease(cf: CFTypeRef);
    fn CFDictionaryCreate(
        allocator: CFAllocatorRef,
        keys: *const *const c_void,
        values: *const *const c_void,
        num: isize,
        kcb: *const CFDictionaryKeyCallBacks,
        vcb: *const CFDictionaryValueCallBacks,
    ) -> CFDictionaryRef;
    fn CFNumberCreate(allocator: CFAllocatorRef, the_type: isize, value_ptr: *const c_void) -> CFNumberRef;
    fn CFArrayGetCount(a: CFArrayRef) -> isize;
    fn CFArrayGetValueAtIndex(a: CFArrayRef, i: isize) -> *const c_void;
    fn CFDictionaryContainsKey(d: CFDictionaryRef, key: *const c_void) -> u8;
}

#[link(name = "CoreVideo", kind = "framework")]
extern "C" {
    static kCVPixelBufferPixelFormatTypeKey: CFStringRef;
    static kCVPixelBufferIOSurfacePropertiesKey: CFStringRef;
    fn CVPixelBufferCreate(
        allocator: CFAllocatorRef,
        width: usize,
        height: usize,
        format: u32,
        attrs: CFDictionaryRef,
        out: *mut CVPixelBufferRef,
    ) -> i32;
    fn CVPixelBufferLockBaseAddress(pb: CVPixelBufferRef, flags: u64) -> i32;
    fn CVPixelBufferUnlockBaseAddress(pb: CVPixelBufferRef, flags: u64) -> i32;
    fn CVPixelBufferGetBaseAddress(pb: CVPixelBufferRef) -> *mut u8;
    fn CVPixelBufferGetBytesPerRow(pb: CVPixelBufferRef) -> usize;
    fn CVPixelBufferGetWidth(pb: CVPixelBufferRef) -> usize;
    fn CVPixelBufferGetHeight(pb: CVPixelBufferRef) -> usize;
    fn CVPixelBufferGetPixelFormatType(pb: CVPixelBufferRef) -> u32;
}

#[link(name = "CoreMedia", kind = "framework")]
extern "C" {
    static kCMSampleAttachmentKey_NotSync: CFStringRef;
    static kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2: CFStringRef;
    static kCMFormatDescriptionColorPrimaries_ITU_R_709_2: CFStringRef;
    static kCMFormatDescriptionTransferFunction_ITU_R_709_2: CFStringRef;
    fn CMSampleBufferGetDataBuffer(sb: CMSampleBufferRef) -> CMBlockBufferRef;
    fn CMSampleBufferGetFormatDescription(sb: CMSampleBufferRef) -> CMFormatDescriptionRef;
    fn CMSampleBufferGetSampleAttachmentsArray(sb: CMSampleBufferRef, create: u8) -> CFArrayRef;
    fn CMBlockBufferGetDataLength(bb: CMBlockBufferRef) -> usize;
    fn CMBlockBufferCopyDataBytes(bb: CMBlockBufferRef, offset: usize, len: usize, dst: *mut c_void) -> OSStatus;
    fn CMBlockBufferCreateWithMemoryBlock(
        allocator: CFAllocatorRef,
        memory: *mut c_void,
        block_len: usize,
        block_allocator: CFAllocatorRef,
        custom: *const c_void,
        offset: usize,
        data_len: usize,
        flags: u32,
        out: *mut CMBlockBufferRef,
    ) -> OSStatus;
    fn CMSampleBufferCreateReady(
        allocator: CFAllocatorRef,
        data: CMBlockBufferRef,
        desc: CMFormatDescriptionRef,
        num_samples: isize,
        num_timing: isize,
        timing: *const c_void,
        num_sizes: isize,
        sizes: *const usize,
        out: *mut CMSampleBufferRef,
    ) -> OSStatus;
    fn CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
        desc: CMFormatDescriptionRef,
        index: usize,
        ptr_out: *mut *const u8,
        size_out: *mut usize,
        count_out: *mut usize,
        nal_len_out: *mut i32,
    ) -> OSStatus;
    fn CMVideoFormatDescriptionCreateFromHEVCParameterSets(
        allocator: CFAllocatorRef,
        count: usize,
        ptrs: *const *const u8,
        sizes: *const usize,
        nal_len: i32,
        extensions: CFDictionaryRef,
        out: *mut CMFormatDescriptionRef,
    ) -> OSStatus;
}

#[link(name = "VideoToolbox", kind = "framework")]
extern "C" {
    static kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: CFStringRef;
    static kVTCompressionPropertyKey_RealTime: CFStringRef;
    static kVTCompressionPropertyKey_AllowFrameReordering: CFStringRef;
    static kVTCompressionPropertyKey_AverageBitRate: CFStringRef;
    static kVTCompressionPropertyKey_ProfileLevel: CFStringRef;
    static kVTProfileLevel_HEVC_Main_AutoLevel: CFStringRef;
    static kVTCompressionPropertyKey_MaxKeyFrameInterval: CFStringRef;
    static kVTCompressionPropertyKey_ExpectedFrameRate: CFStringRef;
    static kVTEncodeFrameOptionKey_ForceKeyFrame: CFStringRef;
    static kVTCompressionPropertyKey_YCbCrMatrix: CFStringRef;
    static kVTCompressionPropertyKey_ColorPrimaries: CFStringRef;
    static kVTCompressionPropertyKey_TransferFunction: CFStringRef;
    fn VTCompressionSessionCreate(
        allocator: CFAllocatorRef,
        width: i32,
        height: i32,
        codec: u32,
        spec: CFDictionaryRef,
        src_attrs: CFDictionaryRef,
        data_alloc: CFAllocatorRef,
        callback: extern "C" fn(*mut c_void, *mut c_void, OSStatus, u32, CMSampleBufferRef),
        refcon: *mut c_void,
        out: *mut VTCompressionSessionRef,
    ) -> OSStatus;
    fn VTSessionSetProperty(session: *mut c_void, key: CFStringRef, value: CFTypeRef) -> OSStatus;
    fn VTCompressionSessionPrepareToEncodeFrames(session: VTCompressionSessionRef) -> OSStatus;
    fn VTCompressionSessionEncodeFrame(
        session: VTCompressionSessionRef,
        image: CVPixelBufferRef,
        pts: CMTime,
        duration: CMTime,
        frame_props: CFDictionaryRef,
        src_refcon: *mut c_void,
        info_flags: *mut u32,
    ) -> OSStatus;
    fn VTCompressionSessionCompleteFrames(session: VTCompressionSessionRef, until: CMTime) -> OSStatus;
    fn VTCompressionSessionInvalidate(session: VTCompressionSessionRef);
    fn VTDecompressionSessionCreate(
        allocator: CFAllocatorRef,
        desc: CMFormatDescriptionRef,
        spec: CFDictionaryRef,
        dst_attrs: CFDictionaryRef,
        callback: *const VTDecompressionOutputCallbackRecord,
        out: *mut VTDecompressionSessionRef,
    ) -> OSStatus;
    fn VTDecompressionSessionDecodeFrame(
        session: VTDecompressionSessionRef,
        sb: CMSampleBufferRef,
        flags: u32,
        src_refcon: *mut c_void,
        info_out: *mut u32,
    ) -> OSStatus;
    fn VTDecompressionSessionWaitForAsynchronousFrames(session: VTDecompressionSessionRef) -> OSStatus;
    fn VTDecompressionSessionInvalidate(session: VTDecompressionSessionRef);
}

const HEVC: u32 = u32::from_be_bytes(*b"hvc1");
const BGRA: u32 = u32::from_be_bytes(*b"BGRA");
const CF_NUMBER_SINT32: isize = 3;
const CF_NUMBER_FLOAT64: isize = 13;

/// Owned CoreFoundation object, released on drop.
struct Cf(CFTypeRef);
impl Drop for Cf {
    fn drop(&mut self) {
        if !self.0.is_null() {
            // SAFETY: we own one reference to a live CF object.
            unsafe { CFRelease(self.0) }
        }
    }
}

unsafe fn dict(pairs: &[(CFStringRef, CFTypeRef)]) -> Cf {
    let keys: Vec<*const c_void> = pairs.iter().map(|p| p.0).collect();
    let vals: Vec<*const c_void> = pairs.iter().map(|p| p.1).collect();
    // SAFETY: keys/values are valid CF objects; the dictionary retains them.
    Cf(unsafe {
        CFDictionaryCreate(
            ptr::null(),
            keys.as_ptr(),
            vals.as_ptr(),
            pairs.len() as isize,
            &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks,
        )
    })
}
fn num_i32(v: i32) -> Cf {
    // SAFETY: v outlives the call; CFNumberCreate copies it.
    Cf(unsafe { CFNumberCreate(ptr::null(), CF_NUMBER_SINT32, &v as *const i32 as *const c_void) })
}
fn num_f64(v: f64) -> Cf {
    // SAFETY: as above.
    Cf(unsafe { CFNumberCreate(ptr::null(), CF_NUMBER_FLOAT64, &v as *const f64 as *const c_void) })
}

// ------------------------------------------------------------------ encoder
#[derive(Default)]
struct EncOut {
    au: Option<Result<RegionAu, String>>,
}

struct EncSession {
    s: VTCompressionSessionRef,
    w: usize,
    h: usize,
    out: Box<Mutex<EncOut>>,
}
impl Drop for EncSession {
    fn drop(&mut self) {
        // SAFETY: the session is live and owned by us.
        unsafe {
            VTCompressionSessionInvalidate(self.s);
            CFRelease(self.s as CFTypeRef);
        }
    }
}

extern "C" fn enc_callback(
    refcon: *mut c_void,
    _src: *mut c_void,
    status: OSStatus,
    _flags: u32,
    sb: CMSampleBufferRef,
) {
    // SAFETY: refcon is the Box<Mutex<EncOut>> pointer of a live session (sessions are completed
    // before they are dropped); sb is valid for the duration of the callback.
    let out = unsafe { &*(refcon as *const Mutex<EncOut>) };
    let r = if status != 0 || sb.is_null() {
        Err(format!("VideoToolbox encode failed (status {status})"))
    } else {
        unsafe { read_sample(sb) }
    };
    if let Ok(mut o) = out.lock() {
        o.au = Some(r);
    }
}

unsafe fn read_sample(sb: CMSampleBufferRef) -> Result<RegionAu, String> {
    // SAFETY (whole fn): sb is a valid sample buffer from VideoToolbox.
    unsafe {
        let bb = CMSampleBufferGetDataBuffer(sb);
        if bb.is_null() {
            return Err("empty sample buffer".into());
        }
        let len = CMBlockBufferGetDataLength(bb);
        let mut data = vec![0u8; len];
        if CMBlockBufferCopyDataBytes(bb, 0, len, data.as_mut_ptr() as *mut c_void) != 0 {
            return Err("CMBlockBufferCopyDataBytes failed".into());
        }
        let att = CMSampleBufferGetSampleAttachmentsArray(sb, 0);
        let idr = att.is_null()
            || CFArrayGetCount(att) == 0
            || CFDictionaryContainsKey(CFArrayGetValueAtIndex(att, 0), kCMSampleAttachmentKey_NotSync) == 0;
        let mut params = Vec::new();
        if idr {
            let desc = CMSampleBufferGetFormatDescription(sb);
            let (mut count, mut nal) = (0usize, 0i32);
            let (mut p, mut sz) = (ptr::null(), 0usize);
            if CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(desc, 0, &mut p, &mut sz, &mut count, &mut nal) == 0 {
                for i in 0..count {
                    if CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
                        desc,
                        i,
                        &mut p,
                        &mut sz,
                        ptr::null_mut(),
                        ptr::null_mut(),
                    ) == 0
                    {
                        params.push(std::slice::from_raw_parts(p, sz).to_vec());
                    }
                }
            }
            if params.is_empty() {
                return Err("IDR without HEVC parameter sets".into());
            }
        }
        Ok(RegionAu { idr, params, data })
    }
}

/// Hardware HEVC region encoder. `bits_per_pixel` is the per-pixel-per-frame budget; the default
/// matches the whole-frame VideoToolbox reference used in RESULTS.md (8 Mb/s at 1080p60).
pub struct VtEncoder {
    slots: Vec<Option<EncSession>>,
    fps: f64,
    bits_per_pixel: f64,
}
// SAFETY: a VtEncoder (and its sessions) is used from one thread at a time.
unsafe impl Send for VtEncoder {}

impl VtEncoder {
    pub fn new(fps: f64, bits_per_pixel: f64) -> Self {
        VtEncoder { slots: (0..8).map(|_| None).collect(), fps, bits_per_pixel }
    }
    /// Is a hardware HEVC encoder available? (Creates and drops a tiny session.)
    pub fn available() -> bool {
        Self::new(30.0, 0.1).open(64, 64).is_ok()
    }
    fn open(&self, w: usize, h: usize) -> Result<EncSession, String> {
        let out = Box::new(Mutex::new(EncOut::default()));
        let mut s: VTCompressionSessionRef = ptr::null_mut();
        // SAFETY: valid arguments; the callback refcon (the boxed mutex) outlives the session.
        unsafe {
            let spec = dict(&[(kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder, kCFBooleanTrue)]);
            let st = VTCompressionSessionCreate(
                ptr::null(),
                w as i32,
                h as i32,
                HEVC,
                spec.0,
                ptr::null(),
                ptr::null(),
                enc_callback,
                &*out as *const Mutex<EncOut> as *mut c_void,
                &mut s,
            );
            if st != 0 || s.is_null() {
                return Err(format!("no hardware HEVC encoder (VTCompressionSessionCreate {st})"));
            }
            let sess = EncSession { s, w, h, out };
            let rate = (self.bits_per_pixel * (w * h) as f64 * self.fps).max(100_000.0) as i32;
            let (br, kf, fps) = (num_i32(rate), num_i32(1_000_000), num_f64(self.fps));
            for (k, v) in [
                (kVTCompressionPropertyKey_RealTime, kCFBooleanTrue),
                (kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse),
                (kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_HEVC_Main_AutoLevel),
                (kVTCompressionPropertyKey_AverageBitRate, br.0),
                (kVTCompressionPropertyKey_MaxKeyFrameInterval, kf.0),
                (kVTCompressionPropertyKey_ExpectedFrameRate, fps.0),
                // Tag BT.709 so the decoder's YCbCr->RGB matches the encoder's RGB->YCbCr.
                (kVTCompressionPropertyKey_YCbCrMatrix, kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2),
                (kVTCompressionPropertyKey_ColorPrimaries, kCMFormatDescriptionColorPrimaries_ITU_R_709_2),
                (kVTCompressionPropertyKey_TransferFunction, kCMFormatDescriptionTransferFunction_ITU_R_709_2),
            ] {
                VTSessionSetProperty(s, k, v); // best effort: an unsupported property is not fatal
            }
            VTCompressionSessionPrepareToEncodeFrames(s);
            Ok(sess)
        }
    }
}

impl RegionEncoder for VtEncoder {
    fn encode(
        &mut self,
        slot: usize,
        w: usize,
        h: usize,
        channels: usize,
        pixels: &[u8],
        idr: bool,
        frame_no: u64,
    ) -> Result<RegionAu, String> {
        if slot >= self.slots.len() || pixels.len() != w * h * channels || (channels != 3 && channels != 4) {
            return Err("bad region encode arguments".into());
        }
        let reopen = idr || self.slots[slot].as_ref().is_none_or(|s| s.w != w || s.h != h);
        if reopen {
            self.slots[slot] = None;
            self.slots[slot] = Some(self.open(w, h)?);
        }
        let sess = self.slots[slot].as_ref().ok_or("no session")?;
        // SAFETY: CoreVideo calls on a buffer we created and locked; writes stay within
        // bytes_per_row * h of the locked base address.
        unsafe {
            let attrs = dict(&[(kCVPixelBufferIOSurfacePropertiesKey, dict(&[]).0)]);
            let mut pb: CVPixelBufferRef = ptr::null_mut();
            if CVPixelBufferCreate(ptr::null(), w, h, BGRA, attrs.0, &mut pb) != 0 || pb.is_null() {
                return Err("CVPixelBufferCreate failed".into());
            }
            let pbo = Cf(pb as CFTypeRef);
            CVPixelBufferLockBaseAddress(pb, 0);
            let base = CVPixelBufferGetBaseAddress(pb);
            let stride = CVPixelBufferGetBytesPerRow(pb);
            for y in 0..h {
                let row = std::slice::from_raw_parts_mut(base.add(y * stride), w * 4);
                let src = &pixels[y * w * channels..(y + 1) * w * channels];
                for (d, s) in row.chunks_exact_mut(4).zip(src.chunks_exact(channels)) {
                    d[0] = s[2];
                    d[1] = s[1];
                    d[2] = s[0];
                    d[3] = 255;
                }
            }
            CVPixelBufferUnlockBaseAddress(pb, 0);
            let force = if idr || reopen {
                Some(dict(&[(kVTEncodeFrameOptionKey_ForceKeyFrame, kCFBooleanTrue)]))
            } else {
                None
            };
            let pts = cm_time(frame_no as i64, self.fps.round().max(1.0) as i32);
            let st = VTCompressionSessionEncodeFrame(
                sess.s,
                pb,
                pts,
                CM_TIME_INVALID,
                force.as_ref().map_or(ptr::null(), |d| d.0),
                ptr::null_mut(),
                ptr::null_mut(),
            );
            if st != 0 {
                return Err(format!("VTCompressionSessionEncodeFrame {st}"));
            }
            VTCompressionSessionCompleteFrames(sess.s, CM_TIME_INVALID);
            drop(pbo);
        }
        let au = sess.out.lock().map_err(|_| "poisoned")?.au.take();
        let au = au.ok_or("VideoToolbox produced no output")??;
        if (idr || reopen) && !au.idr {
            return Err("VideoToolbox ignored the keyframe request".into());
        }
        Ok(au)
    }
    fn end(&mut self, slot: usize) {
        if let Some(s) = self.slots.get_mut(slot) {
            *s = None;
        }
    }
}

// ------------------------------------------------------------------ decoder
#[derive(Default)]
struct DecOut {
    w: usize,
    h: usize,
    channels: usize,
    pixels: Vec<u8>,
    err: Option<String>,
}

struct DecSession {
    s: VTDecompressionSessionRef,
    desc: CMFormatDescriptionRef,
    params: Vec<Vec<u8>>,
    out: Box<Mutex<DecOut>>,
}
impl Drop for DecSession {
    fn drop(&mut self) {
        // SAFETY: both objects are live and owned by us.
        unsafe {
            VTDecompressionSessionInvalidate(self.s);
            CFRelease(self.s as CFTypeRef);
            CFRelease(self.desc as CFTypeRef);
        }
    }
}

extern "C" fn dec_callback(
    refcon: *mut c_void,
    _src: *mut c_void,
    status: OSStatus,
    _flags: u32,
    img: CVPixelBufferRef,
    _pts: CMTime,
    _dur: CMTime,
) {
    // SAFETY: refcon is the boxed DecOut of a live session; img is valid during the callback.
    let out = unsafe { &*(refcon as *const Mutex<DecOut>) };
    let Ok(mut o) = out.lock() else { return };
    if status != 0 || img.is_null() {
        o.err = Some(format!("VideoToolbox decode failed (status {status})"));
        return;
    }
    // SAFETY: read-only access to a locked BGRA buffer, bounded by its width/height/stride.
    unsafe {
        if CVPixelBufferGetPixelFormatType(img) != BGRA
            || CVPixelBufferGetWidth(img) < o.w
            || CVPixelBufferGetHeight(img) < o.h
        {
            o.err = Some("unexpected decoded buffer".into());
            return;
        }
        CVPixelBufferLockBaseAddress(img, 1);
        let base = CVPixelBufferGetBaseAddress(img);
        let stride = CVPixelBufferGetBytesPerRow(img);
        let (w, h, c) = (o.w, o.h, o.channels);
        o.pixels.resize(w * h * c, 0);
        for y in 0..h {
            let row = std::slice::from_raw_parts(base.add(y * stride), w * 4);
            let dst = &mut o.pixels[y * w * c..(y + 1) * w * c];
            for (d, s) in dst.chunks_exact_mut(c).zip(row.chunks_exact(4)) {
                d[0] = s[2];
                d[1] = s[1];
                d[2] = s[0];
                if c == 4 {
                    d[3] = 255;
                }
            }
        }
        CVPixelBufferUnlockBaseAddress(img, 1);
        o.err = None;
    }
}

/// VideoToolbox HEVC region decoder.
#[derive(Default)]
pub struct VtDecoder {
    slots: Vec<Option<DecSession>>,
}
// SAFETY: used from one thread at a time.
unsafe impl Send for VtDecoder {}

impl VtDecoder {
    pub fn new() -> Self {
        VtDecoder { slots: (0..8).map(|_| None).collect() }
    }
    fn open(params: &[Vec<u8>]) -> Result<DecSession, String> {
        let ptrs: Vec<*const u8> = params.iter().map(|p| p.as_ptr()).collect();
        let sizes: Vec<usize> = params.iter().map(Vec::len).collect();
        let out = Box::new(Mutex::new(DecOut::default()));
        let mut desc: CMFormatDescriptionRef = ptr::null_mut();
        let mut s: VTDecompressionSessionRef = ptr::null_mut();
        // SAFETY: parameter-set pointers are valid for the call; the callback refcon outlives
        // the session.
        unsafe {
            if CMVideoFormatDescriptionCreateFromHEVCParameterSets(
                ptr::null(),
                params.len(),
                ptrs.as_ptr(),
                sizes.as_ptr(),
                4,
                ptr::null(),
                &mut desc,
            ) != 0
                || desc.is_null()
            {
                return Err("bad HEVC parameter sets".into());
            }
            let fmt = num_i32(BGRA as i32);
            let attrs = dict(&[(kCVPixelBufferPixelFormatTypeKey, fmt.0)]);
            let rec = VTDecompressionOutputCallbackRecord {
                callback: dec_callback,
                refcon: &*out as *const Mutex<DecOut> as *mut c_void,
            };
            let st = VTDecompressionSessionCreate(ptr::null(), desc, ptr::null(), attrs.0, &rec, &mut s);
            if st != 0 || s.is_null() {
                CFRelease(desc as CFTypeRef);
                return Err(format!("VTDecompressionSessionCreate {st}"));
            }
        }
        Ok(DecSession { s, desc, params: params.to_vec(), out })
    }
}

impl RegionDecoder for VtDecoder {
    fn decode(
        &mut self,
        slot: usize,
        w: usize,
        h: usize,
        channels: usize,
        au: &RegionAu,
        out: &mut [u8],
    ) -> Result<(), String> {
        if slot >= self.slots.len() || out.len() != w * h * channels {
            return Err("bad region decode arguments".into());
        }
        if au.idr && self.slots[slot].as_ref().is_none_or(|s| s.params != au.params) {
            self.slots[slot] = None;
            self.slots[slot] = Some(Self::open(&au.params)?);
        }
        let sess = self.slots[slot].as_ref().ok_or("region AU before its IDR")?;
        {
            let mut o = sess.out.lock().map_err(|_| "poisoned")?;
            o.w = w;
            o.h = h;
            o.channels = channels;
            o.err = Some("no frame decoded".into());
        }
        // SAFETY: the block buffer copies nothing: it references `au.data`, which outlives the
        // synchronous decode (we wait for completion before returning).
        unsafe {
            let mut bb: CMBlockBufferRef = ptr::null_mut();
            if CMBlockBufferCreateWithMemoryBlock(
                ptr::null(),
                au.data.as_ptr() as *mut c_void,
                au.data.len(),
                kCFAllocatorNull,
                ptr::null(),
                0,
                au.data.len(),
                0,
                &mut bb,
            ) != 0
            {
                return Err("CMBlockBufferCreateWithMemoryBlock failed".into());
            }
            let bbo = Cf(bb as CFTypeRef);
            let mut sb: CMSampleBufferRef = ptr::null_mut();
            let size = au.data.len();
            if CMSampleBufferCreateReady(ptr::null(), bb, sess.desc, 1, 0, ptr::null(), 1, &size, &mut sb) != 0 {
                return Err("CMSampleBufferCreateReady failed".into());
            }
            let sbo = Cf(sb as CFTypeRef);
            let st = VTDecompressionSessionDecodeFrame(sess.s, sb, 0, ptr::null_mut(), ptr::null_mut());
            VTDecompressionSessionWaitForAsynchronousFrames(sess.s);
            drop(sbo);
            drop(bbo);
            if st != 0 {
                return Err(format!("VTDecompressionSessionDecodeFrame {st}"));
            }
        }
        let mut o = sess.out.lock().map_err(|_| "poisoned")?;
        if let Some(e) = o.err.take() {
            return Err(e);
        }
        out.copy_from_slice(&o.pixels);
        Ok(())
    }
    fn end(&mut self, slot: usize) {
        if let Some(s) = self.slots.get_mut(slot) {
            *s = None;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn hevc_region_round_trip() {
        if !VtEncoder::available() {
            eprintln!("no hardware HEVC encoder; skipping");
            return;
        }
        let (w, h) = (320, 192);
        let mut enc = VtEncoder::new(60.0, 0.3);
        let mut dec = VtDecoder::new();
        let mut out = vec![0u8; w * h * 3];
        let mut psnrs = Vec::new();
        for f in 0..10u64 {
            let px: Vec<u8> = (0..w * h)
                .flat_map(|i| {
                    let (x, y) = ((i % w) as u64, (i / w) as u64);
                    [
                        ((x + f * 3) * 255 / (w as u64 + 30)) as u8,
                        (y * 255 / h as u64) as u8,
                        ((x + y) * 255 / (w + h) as u64) as u8,
                    ]
                })
                .collect();
            let au = enc.encode(0, w, h, 3, &px, f == 0, f).unwrap();
            assert_eq!(au.idr, f == 0);
            dec.decode(0, w, h, 3, &au, &mut out).unwrap();
            let mse: f64 = px.iter().zip(&out).map(|(&a, &b)| (f64::from(a) - f64::from(b)).powi(2)).sum::<f64>()
                / px.len() as f64;
            let psnr = 10.0 * (255.0f64 * 255.0 / mse.max(1e-9)).log10();
            eprintln!("frame {f}: {} bytes, PSNR {psnr:.1} dB", au.data.len());
            psnrs.push(psnr);
        }
        // VideoToolbox's real-time rate control starts low and converges; judge the steady state.
        let tail = psnrs[5..].iter().sum::<f64>() / 5.0;
        assert!(tail > 30.0, "steady-state PSNR {tail:.1} dB");
    }
}
