//! The C ABI (include/wam_editor_core.h). The only module allowed `unsafe`:
//! each function turns its pointers into slices after checking them for
//! null and the length for overflow, and nothing here panics across the
//! boundary (panic = "abort" in Cargo.toml in any case).
#![allow(unsafe_code)]

use crate::{cache, color, history, keys, mix, peaks, threepoint, view, waveform};
use std::slice;

/// Opaque to C: an in-progress peak extraction.
pub struct WamPeaks {
    acc: peaks::PeakAccumulator,
    carry: Option<u8>,
    done: Option<Vec<peaks::Peak>>,
}

/// # Safety
/// `ptr` must be null or valid for `len` reads.
unsafe fn bytes<'a>(ptr: *const u8, len: usize) -> &'a [u8] {
    if ptr.is_null() || len == 0 {
        &[]
    } else {
        unsafe { slice::from_raw_parts(ptr, len) }
    }
}

/// A new extraction over buckets of `samples_per_bucket` samples, keeping at
/// most `max_buckets`. Free it with wam_peaks_free.
#[no_mangle]
pub extern "C" fn wam_peaks_new(samples_per_bucket: u32, max_buckets: u32) -> *mut WamPeaks {
    Box::into_raw(Box::new(WamPeaks {
        acc: peaks::PeakAccumulator::new(samples_per_bucket as usize, max_buckets as usize),
        carry: None,
        done: None,
    }))
}

/// Feeds little-endian s16 mono PCM bytes. Ignored after wam_peaks_finish.
///
/// # Safety
/// `peaks` from wam_peaks_new; `data` valid for `len` reads (or null).
#[no_mangle]
pub unsafe extern "C" fn wam_peaks_push(p: *mut WamPeaks, data: *const u8, len: usize) {
    let Some(p) = (unsafe { p.as_mut() }) else {
        return;
    };
    if p.done.is_none() {
        let data = unsafe { bytes(data, len) };
        p.acc.push_bytes(&mut p.carry, data);
    }
}

/// Ends the stream; returns the bucket count. Idempotent.
///
/// # Safety
/// `p` from wam_peaks_new.
#[no_mangle]
pub unsafe extern "C" fn wam_peaks_finish(p: *mut WamPeaks) -> usize {
    let Some(p) = (unsafe { p.as_mut() }) else {
        return 0;
    };
    if p.done.is_none() {
        let acc = std::mem::replace(&mut p.acc, peaks::PeakAccumulator::new(1, 0));
        p.done = Some(acc.finish());
    }
    p.done.as_ref().map_or(0, Vec::len)
}

/// Copies up to `capacity` buckets as (min, max) byte pairs into `out`
/// (2 * capacity bytes). Returns the buckets copied; 0 before finish.
///
/// # Safety
/// `p` from wam_peaks_new; `out` valid for 2 * capacity writes.
#[no_mangle]
pub unsafe extern "C" fn wam_peaks_copy(
    p: *const WamPeaks,
    out: *mut u8,
    capacity: usize,
) -> usize {
    let (Some(p), false) = (unsafe { p.as_ref() }, out.is_null()) else {
        return 0;
    };
    let Some(done) = &p.done else { return 0 };
    let n = done.len().min(capacity);
    let Some(len) = n.checked_mul(2) else {
        return 0;
    };
    let out = unsafe { slice::from_raw_parts_mut(out, len) };
    for (pair, peak) in out.chunks_exact_mut(2).zip(done) {
        pair[0] = peak.min;
        pair[1] = peak.max;
    }
    n
}

/// # Safety
/// `p` from wam_peaks_new, or null; not used afterwards.
#[no_mangle]
pub unsafe extern "C" fn wam_peaks_free(p: *mut WamPeaks) {
    if !p.is_null() {
        drop(unsafe { Box::from_raw(p) });
    }
}

/// Renders `buckets` (min, max) pairs into a width x height premultiplied
/// RGBA strip in `rgba` (0xRRGGBBAA). False when sizes disagree.
///
/// # Safety
/// `pairs` valid for 2 * buckets reads; `out` for `out_len` writes.
#[no_mangle]
pub unsafe extern "C" fn wam_waveform_render(
    pairs: *const u8,
    buckets: usize,
    width: u32,
    height: u32,
    rgba: u32,
    out: *mut u8,
    out_len: usize,
) -> bool {
    let Some(pair_len) = buckets.checked_mul(2) else {
        return false;
    };
    if out.is_null() || (pairs.is_null() && buckets != 0) {
        return false;
    }
    let raw = unsafe { bytes(pairs, pair_len) };
    let peaks: Vec<peaks::Peak> = raw
        .chunks_exact(2)
        .map(|p| peaks::Peak {
            min: p[0],
            max: p[1],
        })
        .collect();
    let out = unsafe { slice::from_raw_parts_mut(out, out_len) };
    waveform::render(&peaks, width as usize, height as usize, rgba, out)
}

/// See cache::key.
///
/// # Safety
/// `path` valid for `len` reads.
#[no_mangle]
pub unsafe extern "C" fn wam_cache_key(
    path: *const u8,
    len: usize,
    size: u64,
    mtime_ns: i64,
    kind: u32,
) -> u64 {
    cache::key(unsafe { bytes(path, len) }, size, mtime_ns, kind)
}

/// See cache::evict: sets marks[i] to 1 for each entry to delete.
///
/// # Safety
/// Each array valid for `count` elements.
#[no_mangle]
pub unsafe extern "C" fn wam_cache_evict(
    sizes: *const u64,
    last_used: *const i64,
    count: usize,
    budget: u64,
    marks: *mut u8,
) -> usize {
    if count == 0 || sizes.is_null() || last_used.is_null() || marks.is_null() {
        return 0;
    }
    let sizes = unsafe { slice::from_raw_parts(sizes, count) };
    let last_used = unsafe { slice::from_raw_parts(last_used, count) };
    let marks = unsafe { slice::from_raw_parts_mut(marks, count) };
    let mut flags = vec![false; count];
    let n = cache::evict(sizes, last_used, budget, &mut flags);
    for (m, f) in marks.iter_mut().zip(flags) {
        *m = u8::from(f);
    }
    n
}

/// See [`mix::clip_gain`].
#[no_mangle]
pub extern "C" fn wam_clip_gain(
    t: f64,
    length: f64,
    fade_in: f64,
    fade_out: f64,
    gain_cdb: i32,
) -> f64 {
    mix::clip_gain(t, length, fade_in, fade_out, gain_cdb)
}

/// dBFS of `count` peak pairs (min, max bytes) at linear `gain`.
///
/// # Safety
/// `pairs` valid for `2 * count` reads (or null).
#[no_mangle]
pub unsafe extern "C" fn wam_peak_dbfs(pairs: *const u8, count: usize, gain: f64) -> f64 {
    let Some(len) = count.checked_mul(2) else {
        return -90.0;
    };
    let raw = unsafe { bytes(pairs, len) };
    let pairs: Vec<peaks::Peak> = raw
        .chunks_exact(2)
        .map(|p| peaks::Peak {
            min: p[0],
            max: p[1],
        })
        .collect();
    mix::peak_dbfs(&pairs, gain)
}

/// See [`mix::meter_step`].
#[no_mangle]
pub extern "C" fn wam_meter_step(shown_db: f64, input_db: f64, dt: f64, fall_db_per_s: f64) -> f64 {
    mix::meter_step(shown_db, input_db, dt, fall_db_per_s)
}

/// See [`mix::place`]; writes x, y, w, h to `out` (4 doubles).
///
/// # Safety
/// `out` null or valid for 4 writes.
#[no_mangle]
pub unsafe extern "C" fn wam_place(
    frame_w: f64,
    frame_h: f64,
    src_w: f64,
    src_h: f64,
    scale: i32,
    pos_x: i32,
    pos_y: i32,
    out: *mut f64,
) {
    if out.is_null() {
        return;
    }
    let r = mix::place(frame_w, frame_h, src_w, src_h, scale, pos_x, pos_y);
    unsafe { slice::from_raw_parts_mut(out, 4) }.copy_from_slice(&r);
}

/// The colour grade sampled on a `size`-cubed lattice (red fastest), as
/// `size^3 * 3` floats into `out`; false if `out_len` is not exactly that or
/// `size` is outside 2..=65. Exposure in centi-EV, contrast and saturation in
/// percent, temperature -100..100 (the project file's units).
///
/// # Safety
/// `out` valid for `out_len` writes (or null, which fails).
#[no_mangle]
pub unsafe extern "C" fn wam_color_lut(
    exposure_cev: i32,
    contrast: i32,
    saturation: i32,
    temperature: i32,
    size: u32,
    out: *mut f32,
    out_len: usize,
) -> bool {
    let size = size as usize;
    if out.is_null() || !(2..=65).contains(&size) || out_len != size * size * size * 3 {
        return false;
    }
    let grade = color::Grade {
        exposure_ev: f64::from(exposure_cev) / 100.0,
        contrast: f64::from(contrast) / 100.0,
        saturation: f64::from(saturation) / 100.0,
        temperature: f64::from(temperature) / 100.0,
    };
    let values = color::lut(size, &grade);
    unsafe { slice::from_raw_parts_mut(out, out_len) }.copy_from_slice(&values);
    true
}

/// # Safety
/// `ats`, `values`, `eases` each null or valid for `count` reads.
unsafe fn key_list(
    ats: *const f64,
    values: *const f64,
    eases: *const u8,
    count: usize,
) -> Vec<keys::Key> {
    if ats.is_null() || values.is_null() || eases.is_null() || count == 0 {
        return Vec::new();
    }
    let (a, v, e) = unsafe {
        (
            slice::from_raw_parts(ats, count),
            slice::from_raw_parts(values, count),
            slice::from_raw_parts(eases, count),
        )
    };
    (0..count)
        .map(|i| keys::Key {
            at: a[i],
            value: v[i],
            ease: e[i] != 0,
        })
        .collect()
}

/// See [`keys::eval`].
///
/// # Safety
/// As [`key_list`].
#[no_mangle]
pub unsafe extern "C" fn wam_keys_eval(
    ats: *const f64,
    values: *const f64,
    eases: *const u8,
    count: usize,
    t: f64,
    fallback: f64,
) -> f64 {
    keys::eval(&unsafe { key_list(ats, values, eases, count) }, t, fallback)
}

#[no_mangle]
pub extern "C" fn wam_key_segment(from: f64, to: f64, fraction: f64, ease: bool) -> f64 {
    keys::interpolate(from, to, fraction, ease)
}

/// See [`keys::expression`]: written into `out` (NUL-terminated) when it
/// fits; returns the expression's length either way (call again with a
/// buffer of length + 1 if it did not fit).
///
/// # Safety
/// As [`key_list`]; `var` a NUL-terminated string; `out` valid for `capacity`
/// writes (or null with capacity 0).
#[no_mangle]
pub unsafe extern "C" fn wam_keys_expression(
    ats: *const f64,
    values: *const f64,
    eases: *const u8,
    count: usize,
    var: *const std::ffi::c_char,
    fallback: f64,
    out: *mut u8,
    capacity: usize,
) -> usize {
    if var.is_null() {
        return 0;
    }
    let var = unsafe { std::ffi::CStr::from_ptr(var) }.to_string_lossy();
    let text = keys::expression(
        &unsafe { key_list(ats, values, eases, count) },
        &var,
        fallback,
    );
    if !out.is_null() && text.len() < capacity {
        let dest = unsafe { slice::from_raw_parts_mut(out, text.len() + 1) };
        dest[..text.len()].copy_from_slice(text.as_bytes());
        dest[text.len()] = 0;
    }
    text.len()
}

/// See [`view::transform`]: crop fractions (1/10000), rotation in
/// centi-degrees (the project file's units). Writes 6 matrix values and 4
/// mask values; also the output size (2) when `size` is not null.
///
/// # Safety
/// `matrix` valid for 6 writes, `mask` for 4, `size` null or for 2.
#[no_mangle]
pub unsafe extern "C" fn wam_effect_view(
    src_w: f64,
    src_h: f64,
    view_w: f64,
    view_h: f64,
    crop: *const i32,
    rotation_cdeg: i32,
    flip_h: bool,
    flip_v: bool,
    matrix: *mut f64,
    mask: *mut f64,
    size: *mut f64,
) -> bool {
    if crop.is_null()
        || matrix.is_null()
        || mask.is_null()
        || !(src_w > 0.0 && src_h > 0.0 && view_w > 0.0 && view_h > 0.0)
    {
        return false;
    }
    let c = unsafe { slice::from_raw_parts(crop, 4) };
    let shape = view::Shape {
        crop: [0, 1, 2, 3].map(|i| f64::from(c[i]) / 10000.0),
        rotation_deg: f64::from(rotation_cdeg) / 100.0,
        flip_h,
        flip_v,
    };
    let (m, k) = view::transform(src_w, src_h, view_w, view_h, &shape);
    unsafe { slice::from_raw_parts_mut(matrix, 6) }.copy_from_slice(&m);
    unsafe { slice::from_raw_parts_mut(mask, 4) }.copy_from_slice(&k);
    if !size.is_null() {
        let (w, h) = view::output_size(src_w, src_h, &shape);
        unsafe { slice::from_raw_parts_mut(size, 2) }.copy_from_slice(&[w, h]);
    }
    true
}

/// See [`threepoint::resolve`]. Marks below zero are unset. Writes source
/// in, source out, timeline at, duration and speed (64ths) to `out` (5
/// values) and returns 0, or returns the refusal's code and writes nothing.
///
/// # Safety
/// `out` null or valid for 5 writes.
#[no_mangle]
pub unsafe extern "C" fn wam_three_point(
    source_in: i64,
    source_out: i64,
    timeline_in: i64,
    timeline_out: i64,
    source_duration: i64,
    playhead: i64,
    fit_to_fill: bool,
    out: *mut i64,
) -> i32 {
    if out.is_null() {
        return threepoint::Refusal::BadInput as i32;
    }
    let mark = |t: i64| (t >= 0).then_some(t);
    let marks = threepoint::Marks {
        source_in: mark(source_in),
        source_out: mark(source_out),
        timeline_in: mark(timeline_in),
        timeline_out: mark(timeline_out),
    };
    match threepoint::resolve(marks, source_duration, playhead, fit_to_fill) {
        Ok(e) => {
            unsafe { slice::from_raw_parts_mut(out, 5) }.copy_from_slice(&[
                e.source_in,
                e.source_out,
                e.at,
                e.duration,
                e.speed,
            ]);
            0
        }
        Err(r) => r as i32,
    }
}

/// Opaque to C: the undo history (history.rs).
pub type WamHistory = history::History;

fn stack(s: u32) -> Option<usize> {
    match s {
        0 => Some(history::PAST),
        1 => Some(history::FUTURE),
        _ => None,
    }
}

/// A new, empty history. Free it with wam_history_free.
#[no_mangle]
pub extern "C" fn wam_history_new(depth: usize, max_bytes: usize) -> *mut WamHistory {
    Box::into_raw(Box::new(history::History::new(depth, max_bytes)))
}

/// An independent copy (null for null).
///
/// # Safety
/// `h` from wam_history_new or wam_history_clone, or null.
#[no_mangle]
pub unsafe extern "C" fn wam_history_clone(h: *const WamHistory) -> *mut WamHistory {
    match unsafe { h.as_ref() } {
        Some(h) => Box::into_raw(Box::new(h.clone())),
        None => std::ptr::null_mut(),
    }
}

/// # Safety
/// `h` from wam_history_new or wam_history_clone, or null; not used afterwards.
#[no_mangle]
pub unsafe extern "C" fn wam_history_free(h: *mut WamHistory) {
    if !h.is_null() {
        drop(unsafe { Box::from_raw(h) });
    }
}

/// Pushes a snapshot of `count` chunks on `stack`: chunk i is the next
/// lens[i] bytes of `data`. False (nothing pushed) when the lengths do not
/// add up to `data_len` or the stack is unknown.
///
/// # Safety
/// `h` a live history; `data` valid for `data_len` reads; `lens` for `count`.
#[no_mangle]
pub unsafe extern "C" fn wam_history_push(
    h: *mut WamHistory,
    which: u32,
    data: *const u8,
    data_len: usize,
    lens: *const usize,
    count: usize,
) -> bool {
    let (Some(h), Some(which)) = (unsafe { h.as_mut() }, stack(which)) else {
        return false;
    };
    if lens.is_null() && count != 0 {
        return false;
    }
    let data = unsafe { bytes(data, data_len) };
    let lens: &[usize] = if count == 0 {
        &[]
    } else {
        unsafe { slice::from_raw_parts(lens, count) }
    };
    let total = lens.iter().try_fold(0usize, |a, &l| a.checked_add(l));
    if total != Some(data.len()) {
        return false;
    }
    let mut at = 0;
    h.push(
        which,
        lens.iter().map(|&l| {
            let chunk = &data[at..at + l];
            at += l;
            chunk
        }),
    );
    true
}

/// Whether any of the newest records has a one-byte first chunk equal to tag.
///
/// # Safety
/// `h` a live history or null.
#[no_mangle]
pub unsafe extern "C" fn wam_history_contains_tag(
    h: *const WamHistory,
    which: u32,
    steps: usize,
    tag: u8,
) -> bool {
    match (unsafe { h.as_ref() }, stack(which)) {
        (Some(h), Some(which)) => h.contains_tag(which, steps, tag),
        _ => false,
    }
}

/// Chunks in the top snapshot of `stack` (0 when it is empty).
///
/// # Safety
/// `h` a live history or null.
#[no_mangle]
pub unsafe extern "C" fn wam_history_top(h: *const WamHistory, which: u32) -> usize {
    match (unsafe { h.as_ref() }, stack(which)) {
        (Some(h), Some(which)) => h.top_len(which),
        _ => 0,
    }
}

/// Chunk `index` of the top snapshot of `stack`: its bytes, borrowed until
/// the next call that changes the history. False when out of range.
///
/// # Safety
/// `h` a live history; `data` and `len` valid for one write each.
#[no_mangle]
pub unsafe extern "C" fn wam_history_chunk(
    h: *const WamHistory,
    which: u32,
    index: usize,
    data: *mut *const u8,
    len: *mut usize,
) -> bool {
    let (Some(h), Some(which), false, false) = (
        unsafe { h.as_ref() },
        stack(which),
        data.is_null(),
        len.is_null(),
    ) else {
        return false;
    };
    let Some(chunk) = h.top_chunk(which, index) else {
        return false;
    };
    unsafe {
        *data = chunk.as_ptr();
        *len = chunk.len();
    }
    true
}

/// Drops the top snapshot of `stack`; false when it is empty.
///
/// # Safety
/// `h` a live history or null.
#[no_mangle]
pub unsafe extern "C" fn wam_history_pop(h: *mut WamHistory, which: u32) -> bool {
    match (unsafe { h.as_mut() }, stack(which)) {
        (Some(h), Some(which)) => h.pop(which),
        _ => false,
    }
}

/// # Safety
/// `h` a live history or null.
#[no_mangle]
pub unsafe extern "C" fn wam_history_clear(h: *mut WamHistory, which: u32) {
    if let (Some(h), Some(which)) = (unsafe { h.as_mut() }, stack(which)) {
        h.clear(which);
    }
}

/// Folds the newest `steps` undo steps into one; false if fewer exist.
///
/// # Safety
/// `h` a live history or null.
#[no_mangle]
pub unsafe extern "C" fn wam_history_squash(h: *mut WamHistory, steps: usize) -> bool {
    unsafe { h.as_mut() }.is_some_and(|h| h.squash(steps))
}

/// Drops the oldest undo steps to fit the depth and byte bounds.
///
/// # Safety
/// `h` a live history or null.
#[no_mangle]
pub unsafe extern "C" fn wam_history_trim(h: *mut WamHistory) {
    if let Some(h) = unsafe { h.as_mut() } {
        h.trim();
    }
}

/// Snapshots on `stack`.
///
/// # Safety
/// `h` a live history or null.
#[no_mangle]
pub unsafe extern "C" fn wam_history_len(h: *const WamHistory, which: u32) -> usize {
    match (unsafe { h.as_ref() }, stack(which)) {
        (Some(h), Some(which)) => h.len(which),
        _ => 0,
    }
}

/// The bytes the history holds, each shared chunk counted once.
///
/// # Safety
/// `h` a live history or null.
#[no_mangle]
pub unsafe extern "C" fn wam_history_bytes(h: *const WamHistory) -> usize {
    unsafe { h.as_ref() }.map_or(0, history::History::bytes)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn three_point_through_the_abi() {
        let mut out = [0i64; 5];
        let f = 705_600_000 / 30;
        let r = unsafe {
            wam_three_point(
                10 * f,
                40 * f,
                -1,
                100 * f,
                300 * f,
                0,
                false,
                out.as_mut_ptr(),
            )
        };
        assert_eq!((r, out), (0, [10 * f, 40 * f, 70 * f, 30 * f, 64]));
        let r =
            unsafe { wam_three_point(0, 60 * f, 0, 30 * f, 300 * f, 0, false, out.as_mut_ptr()) };
        assert_eq!(r, 3);
        assert_eq!(
            unsafe { wam_three_point(-1, -1, -1, -1, 1, 0, false, std::ptr::null_mut()) },
            1
        );
    }

    #[test]
    fn round_trip_through_the_abi() {
        let pcm: Vec<u8> = [0i16, 1000, -1000, 0]
            .iter()
            .flat_map(|s| s.to_le_bytes())
            .collect();
        unsafe {
            let p = wam_peaks_new(2, 100);
            wam_peaks_push(p, pcm.as_ptr(), 3); // split mid-sample
            wam_peaks_push(p, pcm.as_ptr().add(3), pcm.len() - 3);
            assert_eq!(wam_peaks_finish(p), 2);
            assert_eq!(wam_peaks_finish(p), 2);
            let mut out = [0u8; 4];
            assert_eq!(wam_peaks_copy(p, out.as_mut_ptr(), 2), 2);
            assert_eq!(
                out,
                [
                    peaks::level(0),
                    peaks::level(1000),
                    peaks::level(-1000),
                    peaks::level(0)
                ]
            );
            let mut strip = vec![0u8; 2 * 4 * 4];
            assert!(wam_waveform_render(
                out.as_ptr(),
                2,
                2,
                4,
                0x000000ff,
                strip.as_mut_ptr(),
                strip.len()
            ));
            assert!(!wam_waveform_render(
                out.as_ptr(),
                2,
                2,
                4,
                0,
                strip.as_mut_ptr(),
                3
            ));
            wam_peaks_free(p);
            wam_peaks_free(std::ptr::null_mut());
            assert_eq!(wam_peaks_copy(std::ptr::null(), out.as_mut_ptr(), 2), 0);
        }
    }
    #[test]
    fn history_through_the_abi() {
        unsafe {
            let h = wam_history_new(10, usize::MAX);
            let data = b"headtrackA";
            let lens = [4usize, 6];
            assert!(wam_history_push(h, 0, data.as_ptr(), 10, lens.as_ptr(), 2));
            assert!(!wam_history_push(h, 0, data.as_ptr(), 9, lens.as_ptr(), 2));
            assert!(!wam_history_push(h, 2, data.as_ptr(), 10, lens.as_ptr(), 2));
            assert!(wam_history_push(
                h,
                1,
                std::ptr::null(),
                0,
                std::ptr::null(),
                0
            ));
            assert_eq!(wam_history_len(h, 0), 1);
            assert_eq!(wam_history_top(h, 0), 2);
            let (mut p, mut n) = (std::ptr::null(), 0usize);
            assert!(wam_history_chunk(h, 0, 1, &mut p, &mut n));
            assert_eq!(slice::from_raw_parts(p, n), b"trackA");
            assert!(!wam_history_chunk(h, 0, 2, &mut p, &mut n));
            let c = wam_history_clone(h);
            assert!(wam_history_squash(h, 1) && !wam_history_squash(h, 2));
            assert!(wam_history_pop(h, 0) && !wam_history_pop(h, 0));
            wam_history_clear(h, 1);
            wam_history_trim(h);
            assert_eq!(wam_history_bytes(h), 0);
            assert!(wam_history_bytes(c) > 0 && wam_history_len(c, 0) == 1);
            wam_history_free(h);
            wam_history_free(c);
            wam_history_free(std::ptr::null_mut());
            assert_eq!(wam_history_len(std::ptr::null(), 0), 0);
            assert!(wam_history_clone(std::ptr::null()).is_null());
        }
    }
}
