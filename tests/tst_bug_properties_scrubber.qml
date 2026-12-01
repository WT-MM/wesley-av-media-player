import QtQuick
import QtTest
import "../qml" as Wam

// Property tests for fixed Scrubber bugs, run headless by qmltestrunner
// (QT_QPA_PLATFORM=offscreen). Ledger: docs/bug-properties.md.
//
// The pattern for QML rows: a seeded generator draws a sequence of the
// operations the component's callers perform, applies them to the real
// component, and checks each state against a small model. Cases are
// deterministic: case N draws from seed base+N, and a failure prints the seed
// and the operation trace. (qmltestrunner gives QML no environment access, so
// replay is by setting `onlySeed` below.)
Item {
    id: root
    width: 400
    height: 100

    Component {
        id: scrubberComponent

        Wam.Scrubber {
            width: 320
            height: 44
            from: 0
            to: 100
        }
    }

    TestCase {
        id: testCase
        name: "ScrubberProperties"
        when: windowShown

        readonly property int onlySeed: -1

        // mulberry32: a 32-bit seedable generator, the same on every engine.
        function generator(seed) {
            let state = seed >>> 0;
            return {
                next: function() {
                    state = (state + 0x6D2B79F5) >>> 0;
                    let t = state;
                    t = Math.imul(t ^ (t >>> 15), t | 1);
                    t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
                    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
                },
                range: function(low, high) {
                    return low + Math.floor(this.next() * (high - low + 1));
                },
                chance: function(numerator, denominator) {
                    return this.next() * denominator < numerator;
                }
            };
        }

        function forAll(property, baseSeed, cases, body) {
            let first = baseSeed;
            let last = baseSeed + cases;
            if (onlySeed >= 0) {
                first = onlySeed;
                last = onlySeed + 1;
            }
            let failed = 0;
            let firstFailure = "";
            for (let seed = first; seed < last; ++seed) {
                const trace = [];
                const verdict = body(generator(seed), trace);
                if (verdict === "")
                    continue;
                if (++failed === 1)
                    firstFailure = "[seed " + seed + "] " + verdict
                        + "; ops: " + trace.join(", ");
            }
            verify(failed === 0, property + ": " + failed + "/" + cases
                   + " failing case(s). First: " + firstFailure);
        }

        // Q-01 (03cfadb, B026): a seek committed just before a media change
        // held the handle on the old file's position for up to 1.5 s, because
        // only playback reaching the target (or the settle timer) ended the
        // wait.
        // Rule: under any sequence of keyboard seeks, drags, position updates
        // and source changes, the handle shows the media position exactly
        // when the scrubber is idle; a source change ends settling at once,
        // so after it the handle never holds a target from the previous
        // source; every commit emits exactly the handle it leaves.
        function test_q01_sourceChangeEndsSettling() {
            forAll("Q-01 a source change never leaves the handle on the old media",
                   0xB6001, 400, function(random, trace) {
                const scrubber = createTemporaryObject(scrubberComponent, root);
                if (scrubber === null)
                    return "no scrubber";
                const commits = [];
                scrubber.seekRequested.connect(function(seconds) {
                    commits.push(seconds);
                });
                const pointer = function(fraction) {
                    return scrubber.leftPadding + scrubber.availableWidth * fraction;
                };
                let model = "idle";
                let sources = 0;
                let expectedCommits = 0;
                const steps = random.range(4, 30);
                for (let step = 0; step < steps; ++step) {
                    const op = random.range(0, 5);
                    if (op === 0) {
                        const delta = random.range(-40, 40);
                        trace.push("adjustBy(" + delta + ")");
                        scrubber.adjustBy(delta);
                        ++expectedCommits;
                        if (model !== "scrubbing")
                            model = "settling";
                    } else if (op === 1 && model !== "scrubbing") {
                        const start = random.range(0, 100) / 100;
                        trace.push("press(" + start + ")");
                        scrubber.previewPosition = scrubber.displayPosition;
                        scrubber.beginPreviewPacing();
                        scrubber.previewAt(pointer(start));
                        model = "scrubbing";
                    } else if (op === 2 && model === "scrubbing") {
                        const to = random.range(0, 100) / 100;
                        trace.push("drag(" + to + ")");
                        scrubber.previewAt(pointer(to));
                        scrubber.advancePreviewPacer(random.range(1, 40) / 1000);
                    } else if (op === 3 && model === "scrubbing") {
                        const release = random.range(0, 100) / 100;
                        const cancel = random.chance(1, 4);
                        trace.push(cancel ? "cancel" : "release(" + release + ")");
                        scrubber.finishScrub(pointer(release), !cancel);
                        ++expectedCommits;
                        model = "settling";
                    } else if (op === 4) {
                        // Playback lands anywhere, including on the target.
                        const position = random.chance(1, 4)
                            ? scrubber.previewPosition
                            : random.range(0, 1000) / 10;
                        trace.push("position(" + position + ")");
                        // An unchanged position is no notification.
                        const moved = position !== scrubber.mediaPosition;
                        scrubber.mediaPosition = position;
                        if (model === "settling" && moved
                                && Math.abs(position - scrubber.previewPosition) <= 0.75)
                            model = "idle";
                    } else if (op === 5) {
                        const position = random.range(0, 1000) / 10;
                        trace.push("source+position(" + position + ")");
                        scrubber.source = "file:///media-" + (++sources) + ".mp4";
                        if (scrubber.phase === "settling")
                            return "still settling on the previous source's seek";
                        if (model === "settling")
                            model = "idle";
                        scrubber.mediaPosition = position;
                    } else {
                        continue;
                    }
                    if (scrubber.phase !== model)
                        return "phase " + scrubber.phase + ", model " + model;
                    const shown = scrubber.displayPosition;
                    const wanted = scrubber.boundedValue(
                        model === "idle" ? scrubber.mediaPosition
                                         : scrubber.previewPosition);
                    if (Math.abs(shown - wanted) > 1e-9)
                        return "handle " + shown + ", wanted " + wanted;
                    if (commits.length !== expectedCommits)
                        return commits.length + " commits, wanted " + expectedCommits;
                    if (op === 0 || op === 3) {
                        if (Math.abs(commits[commits.length - 1]
                                     - scrubber.previewPosition) > 1e-9)
                            return "commit " + commits[commits.length - 1]
                                + " is not the handle " + scrubber.previewPosition;
                    }
                }
                scrubber.setPhase("idle");
                return "";
            });
        }
        // Q-02 (B329): pointer scrubbing went through Slider.valueAt(), which
        // rounds through stepSize -- the five-second keyboard step -- so a drag
        // snapped onto five-second stops and the handle left the pointer.
        // Rule: for any timeline span and any pointer position, the target is
        // the exact linear interpolation of the pointer over the track, and
        // the handle the preview shows is that target.
        function test_q02_pointerTargetIsContinuous() {
            forAll("Q-02 a pointer target interpolates the timeline exactly",
                   0xB6101, 400, function(random, trace) {
                const scrubber = createTemporaryObject(scrubberComponent, root);
                const from = random.range(0, 50);
                scrubber.from = from;
                scrubber.to = from + random.range(1, 20000) / 10;
                const fraction = random.range(0, 100000) / 100000;
                trace.push("from " + scrubber.from + " to " + scrubber.to
                           + " fraction " + fraction);
                const x = scrubber.leftPadding + scrubber.availableWidth * fraction;
                const wanted = scrubber.from + (scrubber.to - scrubber.from) * fraction;
                const got = scrubber.valueForPointer(x);
                const tolerance = 1e-9 * (scrubber.to - scrubber.from);
                if (Math.abs(got - wanted) > tolerance)
                    return "target " + got + ", wanted " + wanted;
                scrubber.beginPreviewPacing();
                scrubber.previewAt(x);
                if (Math.abs(scrubber.displayPosition - wanted) > tolerance)
                    return "handle " + scrubber.displayPosition + ", wanted " + wanted;
                scrubber.setPhase("idle");
                return "";
            });
        }

        // Q-03 (B398): timeline arrow seeks were not consistently five
        // seconds (the step followed the duration).
        // Rule: for any timeline span and any position, Left/Down and
        // Right/Up commit exactly five seconds back or forward from the
        // handle, clamped to the timeline.
        function test_q03_arrowSeeksAreFiveSeconds() {
            forAll("Q-03 arrow keys seek exactly five seconds",
                   0xB6201, 200, function(random, trace) {
                const scrubber = createTemporaryObject(scrubberComponent, root);
                const commits = [];
                scrubber.seekRequested.connect(function(seconds) {
                    commits.push(seconds);
                });
                scrubber.to = random.range(1, 100000) / 10;
                scrubber.mediaPosition = random.range(0, 1000) / 1000 * scrubber.to;
                scrubber.forceActiveFocus();
                const keys = [Qt.Key_Left, Qt.Key_Right, Qt.Key_Up, Qt.Key_Down];
                const key = keys[random.range(0, 3)];
                const before = scrubber.displayPosition;
                trace.push("to " + scrubber.to + " at " + before + " key " + key);
                keyClick(key);
                const sign = key === Qt.Key_Left || key === Qt.Key_Down ? -1 : 1;
                const wanted = Math.max(0, Math.min(scrubber.to, before + sign * 5));
                if (commits.length !== 1)
                    return commits.length + " commits";
                if (Math.abs(commits[0] - wanted) > 1e-9)
                    return "committed " + commits[0] + ", wanted " + wanted;
                scrubber.setPhase("idle");
                return "";
            });
        }
    }
}
