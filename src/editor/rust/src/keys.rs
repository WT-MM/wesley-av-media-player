//! Keyframe interpolation: the one definition the preview evaluates and the
//! export's FFmpeg expression transcribes (both generated here, from the
//! same segments), so they cannot disagree.
#![forbid(unsafe_code)]

/// One key: time, value, and whether the segment after it eases
/// (smoothstep) rather than moving linearly.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Key {
    pub at: f64,
    pub value: f64,
    pub ease: bool,
}

/// The value at `t`: held before the first key and after the last; between
/// keys a and b, a.value + (b.value - a.value) * p with p linear in time, or
/// p = 3p^2 - 2p^3 when a eases. `fallback` when there are no keys.
pub fn eval(keys: &[Key], t: f64, fallback: f64) -> f64 {
    let (Some(first), Some(last)) = (keys.first(), keys.last()) else {
        return fallback;
    };
    if t <= first.at {
        return first.value;
    }
    if t >= last.at {
        return last.value;
    }
    for pair in keys.windows(2) {
        let (a, b) = (pair[0], pair[1]);
        if t < b.at {
            return interpolate(a.value, b.value, (t - a.at) / (b.at - a.at), a.ease);
        }
    }
    last.value
}

/// Sample one segment selected by the timeline's sorted tick index.
pub fn interpolate(from: f64, to: f64, fraction: f64, ease: bool) -> f64 {
    let p = if ease {
        fraction * fraction * (3.0 - 2.0 * fraction)
    } else {
        fraction
    };
    from + (to - from) * p
}

fn number(v: f64) -> String {
    format!("{v:.6}")
}

/// The same function as an FFmpeg expression of `var` (inserted verbatim,
/// e.g. `T` or `(t-1.5)`): nested `if(lt(...))` over the segments.
pub fn expression(keys: &[Key], var: &str, fallback: f64) -> String {
    let (Some(first), Some(last)) = (keys.first(), keys.last()) else {
        return number(fallback);
    };
    let mut out = format!(
        "if(lte({var},{}),{},",
        number(first.at),
        number(first.value)
    );
    let mut close = 1;
    for pair in keys.windows(2) {
        let (a, b) = (pair[0], pair[1]);
        let p = format!("(({var})-{})/{}", number(a.at), number(b.at - a.at));
        let shaped = if a.ease {
            format!("({p})*({p})*(3-2*({p}))")
        } else {
            p
        };
        out += &format!(
            "if(lt({var},{}),{}+({})*({}),",
            number(b.at),
            number(a.value),
            number(b.value - a.value),
            shaped
        );
        close += 1;
    }
    out += &number(last.value);
    out += &")".repeat(close);
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    const KEYS: [Key; 3] = [
        Key {
            at: 1.0,
            value: 0.0,
            ease: false,
        },
        Key {
            at: 3.0,
            value: 10.0,
            ease: true,
        },
        Key {
            at: 5.0,
            value: 20.0,
            ease: false,
        },
    ];

    #[test]
    fn holds_and_interpolates() {
        assert_eq!(eval(&[], 2.0, 7.0), 7.0);
        assert_eq!(eval(&KEYS, 0.0, 0.0), 0.0);
        assert_eq!(eval(&KEYS, 2.0, 0.0), 5.0); // linear half way
        assert_eq!(eval(&KEYS, 4.0, 0.0), 15.0); // smoothstep is symmetric at its midpoint
        assert!((eval(&KEYS, 3.5, 0.0) - (10.0 + 10.0 * 0.15625)).abs() < 1e-12); // eased: 0.25 -> 0.15625
        assert_eq!(eval(&KEYS, 9.0, 0.0), 20.0);
    }

    /// A tiny evaluator for exactly the expression grammar `expression`
    /// emits, so the text is checked against `eval` at many instants.
    fn run(expr: &str, t: f64) -> f64 {
        fn parse(s: &[u8], i: &mut usize, t: f64) -> f64 {
            let mut v = term(s, i, t);
            while *i < s.len() && (s[*i] == b'+' || s[*i] == b'-') {
                let op = s[*i];
                *i += 1;
                let r = term(s, i, t);
                v = if op == b'+' { v + r } else { v - r };
            }
            v
        }
        fn term(s: &[u8], i: &mut usize, t: f64) -> f64 {
            let mut v = atom(s, i, t);
            while *i < s.len() && (s[*i] == b'*' || s[*i] == b'/') {
                let op = s[*i];
                *i += 1;
                let r = atom(s, i, t);
                v = if op == b'*' { v * r } else { v / r };
            }
            v
        }
        fn atom(s: &[u8], i: &mut usize, t: f64) -> f64 {
            let rest = &s[*i..];
            for (name, n) in [("if(", 3usize), ("lt(", 2), ("lte(", 2)] {
                if rest.starts_with(name.as_bytes()) {
                    *i += name.len();
                    let mut args = Vec::new();
                    for k in 0..n {
                        args.push(parse(s, i, t));
                        *i += 1; // ',' or ')'
                        let _ = k;
                    }
                    return match name {
                        "if(" => {
                            if args[0] != 0.0 {
                                args[1]
                            } else {
                                args[2]
                            }
                        }
                        "lt(" => f64::from(u8::from(args[0] < args[1])),
                        _ => f64::from(u8::from(args[0] <= args[1])),
                    };
                }
            }
            if s[*i] == b'(' {
                *i += 1;
                let v = parse(s, i, t);
                *i += 1;
                return v;
            }
            if s[*i] == b'T' {
                *i += 1;
                return t;
            }
            let start = *i;
            while *i < s.len()
                && (s[*i].is_ascii_digit() || s[*i] == b'.' || (*i == start && s[*i] == b'-'))
            {
                *i += 1;
            }
            std::str::from_utf8(&s[start..*i]).unwrap().parse().unwrap()
        }
        let mut i = 0;
        parse(expr.as_bytes(), &mut i, t)
    }

    #[test]
    fn expression_matches_eval() {
        let expr = expression(&KEYS, "T", 0.0);
        for step in 0..=120 {
            let t = f64::from(step) * 0.05;
            assert!(
                (run(&expr, t) - eval(&KEYS, t, 0.0)).abs() < 1e-5,
                "t={t}: {expr}"
            );
        }
        assert_eq!(expression(&[], "T", 0.5), "0.500000");
    }
}
