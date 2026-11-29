//! Mixing, metering and compositing math for the editor's preview -- the
//! same curves the export's filter graph uses, so what is heard and seen
//! while editing matches the file.
#![forbid(unsafe_code)]

/// Linear gain of a clip at `t` (any unit, clip-relative: 0 = its start):
/// its dB gain times linear fade ramps -- FFmpeg's `afade curve=tri`, which
/// the export uses. Zero outside the clip.
pub fn clip_gain(t: f64, length: f64, fade_in: f64, fade_out: f64, gain_cdb: i32) -> f64 {
    if !(0.0..length).contains(&t) {
        return 0.0;
    }
    let mut g = 10f64.powf(f64::from(gain_cdb) / 2000.0);
    if fade_in > 0.0 && t < fade_in {
        g *= t / fade_in;
    }
    let left = length - t;
    if fade_out > 0.0 && left < fade_out {
        g *= left / fade_out;
    }
    g
}

/// dBFS of a peak window (pairs as in [`crate::peaks::Peak`]) at `gain`;
/// -inf for silence, floored at -90.
pub fn peak_dbfs(pairs: &[crate::peaks::Peak], gain: f64) -> f64 {
    let peak = pairs
        .iter()
        .map(|p| (i32::from(p.max) - 128).max(128 - i32::from(p.min)))
        .max()
        .unwrap_or(0);
    let amplitude = f64::from(peak) / 128.0 * gain;
    if amplitude <= 0.0 {
        return -90.0;
    }
    (20.0 * amplitude.log10()).max(-90.0)
}

/// Meter ballistics: instant attack, a steady fall of `fall_db_per_s`
/// (a PPM-like 20 dB/s by convention) over `dt` seconds.
pub fn meter_step(shown_db: f64, input_db: f64, dt: f64, fall_db_per_s: f64) -> f64 {
    if input_db >= shown_db {
        input_db
    } else {
        (shown_db - fall_db_per_s * dt.max(0.0)).max(input_db)
    }
}

/// Where an upper-track picture lands in a `frame_w` x `frame_h` frame:
/// fitted (aspect kept) into a box `scale` (1/10000) times the frame,
/// centred `pos` (1/10000 of the frame) off centre -- the export's
/// scale+overlay. Returns x, y, w, h in frame pixels (may lie partly off
/// the frame; the caller clips).
pub fn place(
    frame_w: f64,
    frame_h: f64,
    src_w: f64,
    src_h: f64,
    scale: i32,
    pos_x: i32,
    pos_y: i32,
) -> [f64; 4] {
    let box_w = frame_w * f64::from(scale) / 10000.0;
    let box_h = frame_h * f64::from(scale) / 10000.0;
    let (w, h) = if src_w <= 0.0 || src_h <= 0.0 {
        (box_w, box_h)
    } else {
        let fit = (box_w / src_w).min(box_h / src_h);
        (src_w * fit, src_h * fit)
    };
    let x = (frame_w - w) / 2.0 + frame_w * f64::from(pos_x) / 10000.0;
    let y = (frame_h - h) / 2.0 + frame_h * f64::from(pos_y) / 10000.0;
    [x, y, w, h]
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::peaks::Peak;

    #[test]
    fn gain_is_db_times_linear_ramps() {
        assert!((clip_gain(5.0, 10.0, 0.0, 0.0, -600) - 0.501_187).abs() < 1e-5);
        assert_eq!(clip_gain(0.0, 10.0, 2.0, 2.0, 0), 0.0);
        assert!((clip_gain(1.0, 10.0, 2.0, 2.0, 0) - 0.5).abs() < 1e-12);
        assert!((clip_gain(9.5, 10.0, 2.0, 2.0, 0) - 0.25).abs() < 1e-12);
        assert_eq!(clip_gain(10.0, 10.0, 0.0, 0.0, 0), 0.0);
        assert_eq!(clip_gain(-1.0, 10.0, 0.0, 0.0, 0), 0.0);
    }

    #[test]
    fn peaks_to_dbfs() {
        assert_eq!(peak_dbfs(&[Peak { min: 128, max: 128 }], 1.0), -90.0);
        assert!(peak_dbfs(&[Peak { min: 0, max: 255 }], 1.0).abs() < 0.01);
        let half = peak_dbfs(&[Peak { min: 100, max: 192 }], 1.0);
        assert!((half - -6.02).abs() < 0.01, "{half}");
        assert!((peak_dbfs(&[Peak { min: 100, max: 192 }], 0.5) - (half - 6.02)).abs() < 0.01);
    }

    #[test]
    fn meter_attacks_and_falls() {
        assert_eq!(meter_step(-30.0, -10.0, 0.1, 20.0), -10.0);
        assert!((meter_step(-10.0, -60.0, 0.1, 20.0) - -12.0).abs() < 1e-12);
        assert_eq!(meter_step(-10.0, -11.0, 1.0, 20.0), -11.0);
    }

    #[test]
    fn placement_matches_the_export() {
        // Unity: fitted and centred (a 4:3 source pillarboxed in 16:9).
        assert_eq!(
            place(1920.0, 1080.0, 640.0, 480.0, 10000, 0, 0),
            [240.0, 0.0, 1440.0, 1080.0]
        );
        // Half size, a quarter of the frame right and up.
        assert_eq!(
            place(1920.0, 1080.0, 1920.0, 1080.0, 5000, 2500, -2500),
            [960.0, 0.0, 960.0, 540.0]
        );
    }
}
