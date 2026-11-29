//! Where the export's crop / flip / rotate / fit put a picture, as a 2D
//! transform of the picture a player draws by default (the whole source
//! fitted into its view, aspect kept) -- so a preview can move that default
//! picture into the export's place instead of re-rendering it. Top-left
//! origin, y down, as Qt and the export's filters use.
#![forbid(unsafe_code)]

/// Crop fractions per edge, rotation clockwise in degrees, and flips.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Shape {
    pub crop: [f64; 4], // left, top, right, bottom
    pub rotation_deg: f64,
    pub flip_h: bool,
    pub flip_v: bool,
}

/// The size the export's effect chain produces from a `w` x `h` source:
/// the crop, then the rotated picture's bounding box (`rotate ow=rotw`).
pub fn output_size(w: f64, h: f64, s: &Shape) -> (f64, f64) {
    let cw = w * (1.0 - s.crop[0] - s.crop[2]);
    let ch = h * (1.0 - s.crop[1] - s.crop[3]);
    let (sin, cos) = s.rotation_deg.to_radians().sin_cos();
    (
        cw * cos.abs() + ch * sin.abs(),
        cw * sin.abs() + ch * cos.abs(),
    )
}

/// The affine `[a, b, c, d, tx, ty]` (x' = ax + cy + tx, y' = bx + dy + ty)
/// taking the default picture in a `vw` x `vh` view to the export's, and
/// the crop rectangle `[x, y, w, h]` of the default picture to clip to
/// first. The export fits its output into the view the same way the player
/// fits the source (aspect kept, centred).
pub fn transform(w: f64, h: f64, vw: f64, vh: f64, s: &Shape) -> ([f64; 6], [f64; 4]) {
    let s0 = (vw / w).min(vh / h);
    let (fw, fh) = (w * s0, h * s0);
    let (fx, fy) = ((vw - fw) / 2.0, (vh - fh) / 2.0);
    let mask = [
        fx + s.crop[0] * fw,
        fy + s.crop[1] * fh,
        fw * (1.0 - s.crop[0] - s.crop[2]),
        fh * (1.0 - s.crop[1] - s.crop[3]),
    ];
    let (ow, oh) = output_size(w, h, s);
    let k = (vw / ow).min(vh / oh) / s0;
    let (sin, cos) = s.rotation_deg.to_radians().sin_cos();
    let (fx_, fy_) = (
        if s.flip_h { -1.0 } else { 1.0 },
        if s.flip_v { -1.0 } else { 1.0 },
    );
    // M = k * R * F; clockwise rotation in y-down coordinates.
    let (a, b, c, d) = (k * cos * fx_, k * sin * fx_, -k * sin * fy_, k * cos * fy_);
    // The crop's centre goes to the view's centre.
    let (cx, cy) = (mask[0] + mask[2] / 2.0, mask[1] + mask[3] / 2.0);
    let (tx, ty) = (vw / 2.0 - (a * cx + c * cy), vh / 2.0 - (b * cx + d * cy));
    ([a, b, c, d, tx, ty], mask)
}

#[cfg(test)]
mod tests {
    use super::*;

    const NONE: Shape = Shape {
        crop: [0.0; 4],
        rotation_deg: 0.0,
        flip_h: false,
        flip_v: false,
    };

    fn apply(m: &[f64; 6], x: f64, y: f64) -> (f64, f64) {
        (m[0] * x + m[2] * y + m[4], m[1] * x + m[3] * y + m[5])
    }

    #[test]
    fn identity_without_effects() {
        let (m, mask) = transform(640.0, 360.0, 800.0, 600.0, &NONE);
        for (x, y) in [(0.0, 0.0), (100.0, 250.0), (800.0, 600.0)] {
            let (px, py) = apply(&m, x, y);
            assert!((px - x).abs() < 1e-9 && (py - y).abs() < 1e-9);
        }
        assert_eq!(mask, [0.0, 75.0, 800.0, 450.0]);
    }

    #[test]
    fn crop_fills_the_view_like_the_export() {
        // Left half of a 16:9 source: an 8:9 picture, fitted by height.
        let s = Shape {
            crop: [0.0, 0.0, 0.5, 0.0],
            ..NONE
        };
        assert_eq!(output_size(640.0, 360.0, &s), (320.0, 360.0));
        let (m, mask) = transform(640.0, 360.0, 640.0, 360.0, &s);
        assert_eq!(mask, [0.0, 0.0, 320.0, 360.0]);
        // The crop's corners land on an 8:9 rectangle centred in the view.
        let (x0, y0) = apply(&m, 0.0, 0.0);
        let (x1, y1) = apply(&m, 320.0, 360.0);
        assert!(
            (x0 - 160.0).abs() < 1e-9
                && y0.abs() < 1e-9
                && (x1 - 480.0).abs() < 1e-9
                && (y1 - 360.0).abs() < 1e-9
        );
    }

    #[test]
    fn quarter_turn_and_flip() {
        let s = Shape {
            rotation_deg: 90.0,
            ..NONE
        };
        let (ow, oh) = output_size(640.0, 360.0, &s);
        assert!((ow - 360.0).abs() < 1e-9 && (oh - 640.0).abs() < 1e-9);
        // Clockwise: the top-left corner of the picture goes to the top-right.
        let (m, _) = transform(640.0, 360.0, 640.0, 640.0, &s);
        let (x, y) = apply(&m, 0.0, 140.0); // the default picture's top-left (fitted: y 140..500)
        assert!(
            (x - 500.0).abs() < 1e-6 && (y - 0.0).abs() < 1e-6,
            "{x},{y}"
        );
        let f = Shape {
            flip_h: true,
            ..NONE
        };
        let (mf, _) = transform(640.0, 360.0, 640.0, 360.0, &f);
        let (x, _) = apply(&mf, 0.0, 0.0);
        assert!((x - 640.0).abs() < 1e-9);
    }
}
