//! Encoder-side fast kernels (safe Rust, written as per-row array passes so LLVM can
//! auto-vectorise them to NEON). In the encoder every source pixel is known, so INTRA and MIX
//! prediction, error and context computation are data-parallel; only the decoder is inherently
//! serial. Each function must produce exactly the symbol stream of its generic counterpart in
//! `common.rs` (`intra_tile` / `mix_tile` with `EncIo`) — checked by `tests` below and by the
//! property tests, which run both paths.

use crate::common::{C_INTER, C_INTRA, PLANE_BASE};

const DFLT: [i16; 4] = [0, 128, 128, 255];

/// Scratch reused across tiles (sizes for the largest tile, 64x64).
#[derive(Default)]
pub(crate) struct Scratch {
    sym: Vec<u8>,   // per plane symbols, plane-major [p][i]
    bkt: Vec<u8>,   // per plane context bucket
    pred: Vec<i16>, // per candidate predictions [k][p][i] (MIX)
    err: Vec<u8>,   // per candidate errors [k][p][i] (MIX)
}

#[inline(always)]
fn bucket(g: i16) -> u8 {
    u8::from(g > 0)
        + u8::from(g > 2)
        + u8::from(g > 5)
        + u8::from(g > 11)
        + u8::from(g > 23)
        + u8::from(g > 47)
        + u8::from(g > 95)
}
#[inline(always)]
fn zz(d: i16) -> u8 {
    let s = d as u8 as i8 as i16;
    (if s >= 0 { 2 * s } else { -2 * s - 1 }) as u8
}
#[inline(always)]
fn med(a: i16, b: i16, c: i16) -> i16 {
    let (mx, mn) = (a.max(b), a.min(b));
    if c >= mx {
        mn
    } else if c <= mn {
        mx
    } else {
        a + b - c
    }
}

/// MED prediction + activity (|a-c|+|b-c|+|d-b|) for one plane, generic edge rules.
/// Writes pred into `pred` and the activity bucket into `bkt` (both len tw*th).
fn med_plane(pp: &[u8], tw: usize, th: usize, dflt: i16, pred: &mut [i16], bkt: &mut [u8], with_d: bool) {
    // row 0: a = b = c = left (or default at x = 0); d = b
    for x in 0..tw {
        let a = if x > 0 { i16::from(pp[x - 1]) } else { dflt };
        pred[x] = a;
        bkt[x] = 0;
    }
    for y in 1..th {
        let row = &pp[y * tw..(y + 1) * tw];
        let up = &pp[(y - 1) * tw..y * tw];
        let (pr, bk) = (&mut pred[y * tw..(y + 1) * tw], &mut bkt[y * tw..(y + 1) * tw]);
        // x = 0: a = b = c = up; d = up-right (if any) else b
        let b0 = i16::from(up[0]);
        pr[0] = b0;
        let d0 = if with_d && tw > 1 { i16::from(up[1]) } else { b0 };
        bk[0] = bucket((d0 - b0).abs());
        // x >= 1: vectorisable body
        for x in 1..tw {
            let a = i16::from(row[x - 1]);
            let b = i16::from(up[x]);
            let c = i16::from(up[x - 1]);
            let d = if x + 1 < tw { i16::from(up[x + 1]) } else { b };
            pr[x] = med(a, b, c);
            let g = (a - c).abs() + (b - c).abs() + if with_d { (d - b).abs() } else { 0 };
            bk[x] = bucket(g);
        }
    }
}

/// Equivalent of `intra_tile::<EncIo>`: appends (ctx << 8 | sym) in pixel-major order.
pub(crate) fn intra_enc(pl: &[u8], ps: usize, tw: usize, th: usize, ch: usize, out: &mut Vec<u16>, s: &mut Scratch) {
    let n = tw * th;
    s.sym.resize(4 * n, 0);
    s.bkt.resize(4 * n, 0);
    s.pred.resize(n, 0);
    for p in 0..ch {
        let pp = &pl[p * ps..p * ps + n];
        med_plane(pp, tw, th, DFLT[p], &mut s.pred, &mut s.bkt[p * n..(p + 1) * n], true);
        let sy = &mut s.sym[p * n..(p + 1) * n];
        for i in 0..n {
            sy[i] = zz(i16::from(pp[i]) - s.pred[i]);
        }
    }
    emit(out, &s.sym, &s.bkt, n, ch, C_INTRA);
}

fn emit(out: &mut Vec<u16>, sym: &[u8], bkt: &[u8], n: usize, ch: usize, base: usize) {
    out.reserve(n * ch);
    for i in 0..n {
        let mut flag = 0u8;
        for p in 0..ch {
            let sv = sym[p * n + i];
            let ctx = base
                + PLANE_BASE[p]
                + usize::from(bkt[p * n + i])
                + if (p == 1 || p == 2) && flag != 0 { 8 } else { 0 };
            out.push((ctx << 8 | usize::from(sv)) as u16);
            flag |= sv;
        }
    }
}

/// Equivalent of `mix_tile::<EncIo>` (predictor selection by causal neighbour errors).
#[allow(clippy::too_many_arguments)]
pub(crate) fn mix_enc(
    pl: &[u8],
    rv: &[u8],
    r0: Option<&[u8]>,
    ps: usize,
    tw: usize,
    th: usize,
    ch: usize,
    out: &mut Vec<u16>,
    s: &mut Scratch,
) {
    let n = tw * th;
    let kn = if r0.is_some() { 3 } else { 2 };
    s.pred.resize(3 * 4 * n, 0);
    s.err.resize(3 * 4 * n, 0);
    s.sym.resize(4 * n, 0);
    s.bkt.resize(4 * n, 0);
    // candidate predictions and their errors (all known in the encoder)
    for p in 0..ch {
        let pp = &pl[p * ps..p * ps + n];
        let (k0, rest) = s.pred.split_at_mut(4 * n);
        let (k1, k2) = rest.split_at_mut(4 * n);
        let (k0, k1, k2) = (&mut k0[p * n..(p + 1) * n], &mut k1[p * n..(p + 1) * n], &mut k2[p * n..(p + 1) * n]);
        let rvp = &rv[p * ps..p * ps + n];
        for i in 0..n {
            k0[i] = i16::from(rvp[i]);
        }
        med_plane(pp, tw, th, DFLT[p], k2, &mut s.bkt[p * n..(p + 1) * n], false);
        match r0 {
            Some(z) => {
                let zp = &z[p * ps..p * ps + n];
                for i in 0..n {
                    k1[i] = i16::from(zp[i]);
                }
            }
            None => k1.copy_from_slice(k2),
        }
        for k in 0..kn {
            let pr = &s.pred[k * 4 * n + p * n..k * 4 * n + (p + 1) * n];
            let er = &mut s.err[k * 4 * n + p * n..k * 4 * n + (p + 1) * n];
            for i in 0..n {
                er[i] = zz(i16::from(pp[i]) - pr[i]);
            }
        }
    }
    // per-pixel selection from left/up neighbour errors (all planes), then residuals
    for y in 0..th {
        for x in 0..tw {
            let i = y * tw + x;
            let mut best = 0usize;
            let mut bs = i32::MAX;
            for k in 0..kn {
                let mut sc = 0i32;
                for p in 0..ch {
                    let e = &s.err[k * 4 * n + p * n..];
                    if x > 0 {
                        sc += i32::from(e[i - 1]);
                    }
                    if y > 0 {
                        sc += i32::from(e[i - tw]);
                    }
                }
                if sc < bs {
                    bs = sc;
                    best = k;
                }
            }
            for p in 0..ch {
                let e = &s.err[best * 4 * n + p * n..];
                let mut ce = 0i16;
                if x > 0 {
                    ce += i16::from(e[i - 1]);
                }
                if y > 0 {
                    ce += i16::from(e[i - tw]);
                }
                s.bkt[p * n + i] = bucket(ce);
                s.sym[p * n + i] = e[i];
            }
        }
    }
    emit(out, &s.sym, &s.bkt, n, ch, C_INTER);
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::common::{intra_tile, mix_tile, EncIo};

    struct R(u64);
    impl R {
        fn next(&mut self) -> u8 {
            self.0 = self.0.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            (self.0 >> 56) as u8
        }
    }

    #[test]
    fn fast_kernels_match_generic() {
        let mut r = R(7);
        let mut s = Scratch::default();
        for case in 0..3000 {
            let (tw, th) = ((r.next() % 64) as usize + 1, (r.next() % 64) as usize + 1);
            let ch = 3 + (case % 2);
            let ps = 64 * 64;
            let smooth = case % 3 == 0;
            let gen = |r: &mut R| -> Vec<u8> {
                let base = r.next();
                (0..4 * ps).map(|i| if smooth { base.wrapping_add((i % 7) as u8) } else { r.next() }).collect()
            };
            let pl = gen(&mut r);
            let rv = gen(&mut r);
            let z = gen(&mut r);
            let (mut a, mut b) = (Vec::new(), Vec::new());
            let mut plc = pl.clone();
            intra_tile(&mut EncIo(&mut a), &mut plc, ps, tw, th, ch).unwrap();
            intra_enc(&pl, ps, tw, th, ch, &mut b, &mut s);
            assert_eq!(a, b, "intra case {case} {tw}x{th}");
            for with_zero in [false, true] {
                let (mut a, mut b) = (Vec::new(), Vec::new());
                let mut err = vec![0u8; 12 * ps];
                let mut plc = pl.clone();
                let r0 = if with_zero { Some(&z[..]) } else { None };
                mix_tile(&mut EncIo(&mut a), &mut plc, &rv, r0, ps, &mut err, tw, th, ch).unwrap();
                mix_enc(&pl, &rv, r0, ps, tw, th, ch, &mut b, &mut s);
                assert_eq!(a, b, "mix case {case} {tw}x{th} zero={with_zero}");
            }
        }
    }
}
