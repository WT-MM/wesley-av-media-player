//! Draws peaks into an RGBA strip: one column per output pixel, a filled
//! vertical span from each column's minimum to its maximum, transparent
//! elsewhere. The editor scales the strip onto a clip, so it is drawn once
//! per source, not per frame.
#![forbid(unsafe_code)]

use crate::peaks::Peak;

/// Fills `out` (width * height * 4 bytes, RGBA, premultiplied) with the
/// waveform of `peaks` in `rgba` (non-premultiplied 0xRRGGBBAA). Returns
/// false, leaving `out` untouched, when the sizes do not agree.
pub fn render(peaks: &[Peak], width: usize, height: usize, rgba: u32, out: &mut [u8]) -> bool {
    if width == 0
        || height == 0
        || width.checked_mul(height).and_then(|n| n.checked_mul(4)) != Some(out.len())
    {
        return false;
    }
    out.fill(0);
    if peaks.is_empty() {
        return true;
    }
    let [r, g, b, a] = rgba.to_be_bytes();
    let premultiply = |c: u8| ((u16::from(c) * u16::from(a) + 127) / 255) as u8;
    let pixel = [premultiply(r), premultiply(g), premultiply(b), a];
    let scale = (height - 1) as f32 / 255.0;
    for x in 0..width {
        // The peaks this column covers, merged.
        let first = x * peaks.len() / width;
        let last = ((x + 1) * peaks.len())
            .div_ceil(width)
            .clamp(first + 1, peaks.len());
        let (lo, hi) = peaks[first..last]
            .iter()
            .fold((u8::MAX, u8::MIN), |(lo, hi), p| {
                (lo.min(p.min), hi.max(p.max))
            });
        // y grows downward: the maximum is nearer the top.
        let top = ((255 - hi) as f32 * scale).round() as usize;
        let bottom = ((255 - lo) as f32 * scale).round() as usize;
        for y in top..=bottom.min(height - 1) {
            let at = (y * width + x) * 4;
            out[at..at + 4].copy_from_slice(&pixel);
        }
    }
    true
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn silence_is_a_centre_line() {
        let peaks = vec![Peak { min: 128, max: 128 }; 10];
        let (w, h) = (10, 9);
        let mut out = vec![0; w * h * 4];
        assert!(render(&peaks, w, h, 0x112233ff, &mut out));
        for y in 0..h {
            for x in 0..w {
                let alpha = out[(y * w + x) * 4 + 3];
                assert_eq!(alpha != 0, y == 4, "x {x} y {y}");
            }
        }
    }

    #[test]
    fn full_scale_fills_the_column() {
        let peaks = vec![Peak { min: 0, max: 255 }];
        let mut out = vec![0; 3 * 5 * 4];
        assert!(render(&peaks, 3, 5, 0xff0000ff, &mut out));
        assert!(out.chunks(4).all(|p| p == [255, 0, 0, 255]));
    }

    #[test]
    fn premultiplies_and_rejects_bad_sizes() {
        let peaks = vec![Peak { min: 0, max: 255 }];
        let mut out = vec![0; 4];
        assert!(render(&peaks, 1, 1, 0xff000080, &mut out));
        assert_eq!(out, [128, 0, 0, 128]);
        assert!(!render(&peaks, 2, 1, 0, &mut out));
        assert!(!render(&peaks, 0, 1, 0, &mut []));
    }

    #[test]
    fn more_columns_than_peaks_still_draw_every_column() {
        let peaks = vec![Peak { min: 0, max: 255 }; 3];
        let (w, h) = (10, 2);
        let mut out = vec![0; w * h * 4];
        assert!(render(&peaks, w, h, 0x000000ff, &mut out));
        for x in 0..w {
            assert_ne!(out[x * 4 + 3], 0, "column {x}");
        }
    }
}
