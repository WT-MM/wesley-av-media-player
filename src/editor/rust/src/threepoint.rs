//! Three-point editing: from the marks a user set on the source and on the
//! timeline, the source range to take and where it lands.
//!
//! Any three of source In, source Out, timeline In and timeline Out decide
//! the fourth; unset source marks default to the source's ends and an unset
//! timeline In to the playhead, so fewer than three marks still edit (the
//! whole clip at the playhead, for one). Four marks that disagree are
//! refused, unless the caller asks for fit-to-fill, which retimes the
//! source onto the timeline range on the model's 1/64 speed grid.
//!
//! All times are model ticks (1/705,600,000 s); clip speed is in 64ths, so
//! a clip at speed `s` taking `n` source ticks lasts `n * 64 / s` (floored),
//! as the C++ model's `Clip::duration`.
#![forbid(unsafe_code)]

/// Unity speed, and the model's limits (25 % .. 400 %).
pub const SPEED_UNITY: i64 = 64;
pub const SPEED_MIN: i64 = 16;
pub const SPEED_MAX: i64 = 256;
/// One week of ticks: the model's ceiling for any time.
pub const MAX_TICKS: i64 = 7 * 24 * 3600 * 705_600_000;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Marks {
    pub source_in: Option<i64>,
    pub source_out: Option<i64>,
    pub timeline_in: Option<i64>,
    pub timeline_out: Option<i64>,
}

/// The edit to make: source `[source_in, source_out)` at `speed` placed at
/// timeline `at`, lasting `duration`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Edit {
    pub source_in: i64,
    pub source_out: i64,
    pub at: i64,
    pub duration: i64,
    pub speed: i64,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Refusal {
    /// A time out of range, or a source with no length.
    BadInput = 1,
    /// An In at or after its Out.
    EmptyRange = 2,
    /// Four marks with different lengths, and no fit-to-fill.
    FourPoints = 3,
    /// The source has too little media for the timeline range.
    SourceTooShort = 4,
    /// Backtiming from the timeline Out would start before zero.
    BeforeStart = 5,
    /// Fit-to-fill would need a speed outside 25 %..400 %.
    SpeedOutOfRange = 6,
}

fn timeline_length(source: i64, speed: i64) -> i64 {
    source * SPEED_UNITY / speed
}

/// The source ticks that last exactly `length` on the timeline at `speed`:
/// the least `n` with `n * 64 / speed >= length`. Exact (floor equals
/// `length`) whenever `length * speed` is a multiple of 64 -- always so for
/// frame-aligned lengths, since every common frame is a multiple of 64
/// ticks -- and otherwise at most one tick long.
fn source_length(length: i64, speed: i64) -> i64 {
    (length * speed + SPEED_UNITY - 1) / SPEED_UNITY
}

fn valid(t: i64) -> bool {
    (0..=MAX_TICKS).contains(&t)
}

/// Resolves the marks into an edit. `source_duration` is the source's
/// length, `playhead` the timeline In when none is marked.
pub fn resolve(
    marks: Marks,
    source_duration: i64,
    playhead: i64,
    fit_to_fill: bool,
) -> Result<Edit, Refusal> {
    let all = [
        marks.source_in,
        marks.source_out,
        marks.timeline_in,
        marks.timeline_out,
    ];
    if source_duration <= 0
        || !valid(source_duration)
        || !valid(playhead)
        || all.iter().flatten().any(|&t| !valid(t))
    {
        return Err(Refusal::BadInput);
    }
    if marks.source_in.is_some_and(|t| t >= source_duration)
        || marks.source_out.is_some_and(|t| t > source_duration)
    {
        return Err(Refusal::SourceTooShort);
    }
    let timeline_range = match (marks.timeline_in, marks.timeline_out) {
        (Some(i), Some(o)) if i >= o => return Err(Refusal::EmptyRange),
        (Some(i), Some(o)) => Some((i, o)),
        _ => None,
    };
    if let (Some(i), Some(o)) = (marks.source_in, marks.source_out) {
        if i >= o {
            return Err(Refusal::EmptyRange);
        }
    }
    let edit = |source_in: i64, source_out: i64, at: i64, speed: i64| {
        let duration = timeline_length(source_out - source_in, speed);
        if at < 0 {
            Err(Refusal::BeforeStart)
        } else if duration <= 0 {
            Err(Refusal::EmptyRange)
        } else if at + duration > MAX_TICKS {
            Err(Refusal::BadInput)
        } else {
            Ok(Edit {
                source_in,
                source_out,
                at,
                duration,
                speed,
            })
        }
    };
    match timeline_range {
        // The timeline range decides the length; the source mark that is
        // set anchors it (the Out backtimes), and with both set they must
        // agree -- or the source is retimed onto the range.
        Some((t_in, t_out)) => {
            let length = t_out - t_in;
            match (marks.source_in, marks.source_out) {
                (Some(s_in), Some(s_out)) => {
                    let source = s_out - s_in;
                    if source == length {
                        return edit(s_in, s_out, t_in, SPEED_UNITY);
                    }
                    if !fit_to_fill {
                        return Err(Refusal::FourPoints);
                    }
                    // Nearest grid speed, then the source range that lasts
                    // exactly the timeline range at it.
                    let speed = (source * SPEED_UNITY + length / 2) / length;
                    if !(SPEED_MIN..=SPEED_MAX).contains(&speed) {
                        return Err(Refusal::SpeedOutOfRange);
                    }
                    let out = s_in + source_length(length, speed);
                    if out > source_duration {
                        return Err(Refusal::SourceTooShort);
                    }
                    edit(s_in, out, t_in, speed)
                }
                (None, Some(s_out)) => {
                    let s_in = s_out - length;
                    if s_in < 0 {
                        return Err(Refusal::SourceTooShort);
                    }
                    edit(s_in, s_out, t_in, SPEED_UNITY)
                }
                (s_in, None) => {
                    let s_in = s_in.unwrap_or(0);
                    let s_out = s_in + length;
                    if s_out > source_duration {
                        return Err(Refusal::SourceTooShort);
                    }
                    edit(s_in, s_out, t_in, SPEED_UNITY)
                }
            }
        }
        // The source decides the length (its unset ends default to the
        // source's own); it lands at the timeline In, else backtimed from
        // the timeline Out, else at the playhead.
        None => {
            let s_in = marks.source_in.unwrap_or(0);
            let s_out = marks.source_out.unwrap_or(source_duration);
            if s_in >= s_out {
                return Err(Refusal::EmptyRange);
            }
            let at = match (marks.timeline_in, marks.timeline_out) {
                (Some(i), _) => i,
                (None, Some(o)) => o - timeline_length(s_out - s_in, SPEED_UNITY),
                (None, None) => playhead,
            };
            edit(s_in, s_out, at, SPEED_UNITY)
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const FRAME: i64 = 705_600_000 / 30;

    /// A small deterministic generator (splitmix64), so failures replay.
    struct Rng(u64);
    impl Rng {
        fn next(&mut self) -> u64 {
            self.0 = self.0.wrapping_add(0x9e37_79b9_7f4a_7c15);
            let mut z = self.0;
            z = (z ^ (z >> 30)).wrapping_mul(0xbf58_476d_1ce4_e5b9);
            z = (z ^ (z >> 27)).wrapping_mul(0x94d0_49bb_1331_11eb);
            z ^ (z >> 31)
        }
        fn frames(&mut self, n: u64) -> i64 {
            (self.next() % n) as i64 * FRAME
        }
        fn maybe(&mut self, n: u64) -> Option<i64> {
            let v = self.frames(n);
            (self.next().is_multiple_of(2)).then_some(v)
        }
    }

    fn m(si: Option<i64>, so: Option<i64>, ti: Option<i64>, to: Option<i64>) -> Marks {
        Marks {
            source_in: si,
            source_out: so,
            timeline_in: ti,
            timeline_out: to,
        }
    }

    #[test]
    fn each_three_points_decide_the_fourth() {
        let d = 300 * FRAME;
        let f = |n: i64| Some(n * FRAME);
        // Source In/Out + timeline In.
        let e = resolve(m(f(10), f(40), f(100), None), d, 0, false).unwrap();
        assert_eq!(
            (e.source_in, e.source_out, e.at, e.duration),
            (10 * FRAME, 40 * FRAME, 100 * FRAME, 30 * FRAME)
        );
        // Source In/Out + timeline Out: backtimed.
        let e = resolve(m(f(10), f(40), None, f(100)), d, 0, false).unwrap();
        assert_eq!(e.at, 70 * FRAME);
        // Source In + timeline range: the source Out follows.
        let e = resolve(m(f(10), None, f(100), f(120)), d, 0, false).unwrap();
        assert_eq!((e.source_out, e.duration), (30 * FRAME, 20 * FRAME));
        // Source Out + timeline range: the source In is backtimed.
        let e = resolve(m(None, f(40), f(100), f(120)), d, 0, false).unwrap();
        assert_eq!(e.source_in, 20 * FRAME);
        // Nothing marked: the whole source at the playhead.
        let e = resolve(Marks::default(), d, 5 * FRAME, false).unwrap();
        assert_eq!((e.source_in, e.source_out, e.at), (0, d, 5 * FRAME));
    }

    #[test]
    fn four_points_are_refused_or_fitted() {
        let d = 300 * FRAME;
        let f = |n: i64| Some(n * FRAME);
        let marks = m(f(0), f(60), f(100), f(130));
        assert_eq!(resolve(marks, d, 0, false), Err(Refusal::FourPoints));
        let e = resolve(marks, d, 0, true).unwrap();
        assert_eq!((e.speed, e.duration, e.at), (128, 30 * FRAME, 100 * FRAME));
        // Agreeing lengths need no fit.
        assert_eq!(
            resolve(m(f(0), f(30), f(100), f(130)), d, 0, false)
                .unwrap()
                .speed,
            64
        );
        // 10x faster is off the grid.
        assert_eq!(
            resolve(m(f(0), f(300), f(0), f(30)), d, 0, true),
            Err(Refusal::SpeedOutOfRange)
        );
    }

    #[test]
    fn refusals() {
        let d = 100 * FRAME;
        let f = |n: i64| Some(n * FRAME);
        assert_eq!(
            resolve(m(f(10), f(10), None, None), d, 0, false),
            Err(Refusal::EmptyRange)
        );
        assert_eq!(
            resolve(m(None, None, f(10), f(5)), d, 0, false),
            Err(Refusal::EmptyRange)
        );
        assert_eq!(
            resolve(m(f(90), None, f(0), f(20)), d, 0, false),
            Err(Refusal::SourceTooShort)
        );
        assert_eq!(
            resolve(m(None, f(5), f(0), f(20)), d, 0, false),
            Err(Refusal::SourceTooShort)
        );
        assert_eq!(
            resolve(m(f(0), f(50), None, f(20)), d, 0, false),
            Err(Refusal::BeforeStart)
        );
        assert_eq!(
            resolve(m(f(0), f(101), None, None), d, 0, false),
            Err(Refusal::SourceTooShort)
        );
        assert_eq!(
            resolve(Marks::default(), 0, 0, false),
            Err(Refusal::BadInput)
        );
        assert_eq!(
            resolve(m(Some(-1), None, None, None), d, 0, false),
            Err(Refusal::BadInput)
        );
    }

    /// Properties over random frame-aligned marks: every accepted edit lies
    /// inside its source, lasts what its range and speed say, honours every
    /// mark the user set (fit-to-fill moves only the source Out, by less
    /// than one speed step), and three marks always reproduce the fourth.
    #[test]
    fn properties() {
        let mut rng = Rng(0x3b0_1e57);
        let mut accepted = 0;
        for _ in 0..200_000 {
            let d = rng.frames(400) + FRAME;
            let marks = m(
                rng.maybe(400),
                rng.maybe(401),
                rng.maybe(600),
                rng.maybe(601),
            );
            let playhead = rng.frames(600);
            let fit = rng.next().is_multiple_of(2);
            let Ok(e) = resolve(marks, d, playhead, fit) else {
                continue;
            };
            accepted += 1;
            assert!(
                0 <= e.source_in && e.source_in < e.source_out && e.source_out <= d,
                "{marks:?} {e:?}"
            );
            assert!((SPEED_MIN..=SPEED_MAX).contains(&e.speed));
            assert_eq!(
                e.duration,
                (e.source_out - e.source_in) * 64 / e.speed,
                "{marks:?} {e:?}"
            );
            assert!(e.at >= 0);
            if let Some(i) = marks.source_in {
                assert_eq!(e.source_in, i);
            }
            if let Some(i) = marks.timeline_in {
                assert_eq!(e.at, i);
            }
            if let Some(o) = marks.timeline_out {
                assert_eq!(e.at + e.duration, o, "{marks:?} {e:?}");
            }
            let four = [
                marks.source_in,
                marks.source_out,
                marks.timeline_in,
                marks.timeline_out,
            ]
            .iter()
            .all(Option::is_some);
            if let Some(o) = marks.source_out {
                if !four || o - e.source_in == e.duration {
                    assert_eq!(e.source_out, o);
                } else {
                    // Fit-to-fill: the nearest grid speed, so the source
                    // taken is within half a 1/64 step of the marked one.
                    let marked = o - e.source_in;
                    let taken = e.source_out - e.source_in;
                    assert!(
                        (marked - taken).abs() <= e.duration / 128 + 1,
                        "{marks:?} {e:?}"
                    );
                }
            }
            if marks.timeline_in.is_none() && marks.timeline_out.is_none() {
                assert_eq!(e.at, playhead);
            }
            // Given the edit's own three points, the fourth comes back.
            if !four {
                let (si, so, ti, to) = (
                    Some(e.source_in),
                    Some(e.source_out),
                    Some(e.at),
                    Some(e.at + e.duration),
                );
                for back in [
                    m(si, so, ti, None),
                    m(si, so, None, to),
                    m(si, None, ti, to),
                    m(None, so, ti, to),
                ] {
                    assert_eq!(resolve(back, d, playhead, false), Ok(e), "{back:?}");
                }
            }
        }
        assert!(
            accepted > 20_000,
            "the generator reaches the accepting cases: {accepted}"
        );
    }
}
