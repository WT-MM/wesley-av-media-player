//! Colour effects as one function of an RGB value, and the 3D LUT that
//! samples it -- the single definition both the export (FFmpeg `lut3d`) and
//! any preview apply, so they cannot disagree.
#![forbid(unsafe_code)]

/// A clip's colour effects: exposure in EV, contrast and saturation as
/// factors (1 = none), temperature -1 (cool) .. 1 (warm).
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Grade {
    pub exposure_ev: f64,
    pub contrast: f64,
    pub saturation: f64,
    pub temperature: f64,
}

fn to_linear(c: f64) -> f64 {
    if c <= 0.04045 {
        c / 12.92
    } else {
        ((c + 0.055) / 1.055).powf(2.4)
    }
}

fn to_srgb(c: f64) -> f64 {
    let c = c.clamp(0.0, 1.0);
    if c <= 0.003_130_8 {
        c * 12.92
    } else {
        1.055 * c.powf(1.0 / 2.4) - 0.055
    }
}

/// One sRGB-encoded colour (0..1 each) through the grade: exposure and
/// temperature in linear light (a warm grade lifts red and lowers blue by up
/// to 10 %), then contrast about mid-grey and saturation about Rec.709 luma
/// in the encoded values, clamped.
pub fn apply(rgb: [f64; 3], g: &Grade) -> [f64; 3] {
    let gain = 2f64.powf(g.exposure_ev);
    let warm = [1.0 + 0.1 * g.temperature, 1.0, 1.0 - 0.1 * g.temperature];
    let mut out = [0.0; 3];
    for i in 0..3 {
        out[i] = to_srgb(to_linear(rgb[i]) * gain * warm[i]);
        out[i] = (out[i] - 0.5) * g.contrast + 0.5;
    }
    let luma = 0.2126 * out[0] + 0.7152 * out[1] + 0.0722 * out[2];
    out.map(|c| (luma + (c - luma) * g.saturation).clamp(0.0, 1.0))
}

/// The grade sampled on a `size`-cubed lattice, red varying fastest (the
/// `.cube` order), as RGB triples.
pub fn lut(size: usize, g: &Grade) -> Vec<f32> {
    let step = 1.0 / (size.max(2) - 1) as f64;
    let mut out = Vec::with_capacity(size * size * size * 3);
    for b in 0..size {
        for gr in 0..size {
            for r in 0..size {
                let c = apply([r as f64 * step, gr as f64 * step, b as f64 * step], g);
                out.extend(c.iter().map(|&v| v as f32));
            }
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    const NONE: Grade = Grade {
        exposure_ev: 0.0,
        contrast: 1.0,
        saturation: 1.0,
        temperature: 0.0,
    };

    #[test]
    fn no_grade_is_identity() {
        for v in [0.0, 0.2, 0.5, 0.9, 1.0] {
            let c = apply([v, v * 0.5, 1.0 - v], &NONE);
            assert!(
                (c[0] - v).abs() < 1e-9
                    && (c[1] - v * 0.5).abs() < 1e-9
                    && (c[2] - (1.0 - v)).abs() < 1e-9
            );
        }
    }

    #[test]
    fn saturation_zero_is_luma() {
        let c = apply(
            [1.0, 0.0, 0.0],
            &Grade {
                saturation: 0.0,
                ..NONE
            },
        );
        assert!(c.iter().all(|&v| (v - 0.2126).abs() < 1e-9), "{c:?}");
    }

    #[test]
    fn one_stop_doubles_linear_light() {
        let c = apply(
            [0.5, 0.5, 0.5],
            &Grade {
                exposure_ev: 1.0,
                ..NONE
            },
        );
        assert!((to_linear(c[0]) - 2.0 * to_linear(0.5)).abs() < 1e-9);
        let white = apply(
            [1.0, 1.0, 1.0],
            &Grade {
                exposure_ev: 2.0,
                ..NONE
            },
        );
        assert!(
            white.iter().all(|&v| (v - 1.0).abs() < 1e-12),
            "clips at white: {white:?}"
        );
    }

    #[test]
    fn contrast_pivots_on_mid_grey_and_warmth_tilts() {
        let c = apply(
            [0.5, 0.25, 0.75],
            &Grade {
                contrast: 2.0,
                ..NONE
            },
        );
        assert!((c[0] - 0.5).abs() < 1e-9 && c[1].abs() < 1e-9 && (c[2] - 1.0).abs() < 1e-9);
        let w = apply(
            [0.5, 0.5, 0.5],
            &Grade {
                temperature: 1.0,
                ..NONE
            },
        );
        assert!(w[0] > 0.5 && (w[1] - 0.5).abs() < 1e-9 && w[2] < 0.5);
    }

    #[test]
    fn lut_corners_and_order() {
        let l = lut(2, &NONE);
        assert_eq!(l.len(), 24);
        assert_eq!(&l[3..6], &[1.0, 0.0, 0.0]); // second entry: red varies fastest
        assert_eq!(&l[21..24], &[1.0, 1.0, 1.0]);
    }
}
