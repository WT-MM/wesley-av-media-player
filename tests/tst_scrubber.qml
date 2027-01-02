import QtQuick
import QtTest
import "../qml" as Wam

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
        name: "ScrubberFramePacing"
        when: windowShown
        property var scrubber: null
        property var previews: []
        property var commits: []

        function pointerAt(fraction) {
            return scrubber.leftPadding + scrubber.availableWidth * fraction;
        }

        function init() {
            previews = [];
            commits = [];
            scrubber = createTemporaryObject(scrubberComponent, root);
            verify(scrubber !== null, "Scrubber must instantiate");
            verify(scrubber.availableWidth > 0,
                   "Scrubber must expose a usable timeline width");
            scrubber.previewSeekRequested.connect(function(seconds) {
                testCase.previews.push(seconds);
            });
            scrubber.seekRequested.connect(function(seconds) {
                testCase.commits.push(seconds);
            });
        }

        function cleanup() {
            if (scrubber !== null)
                scrubber.setPhase("idle");
            scrubber = null;
        }

        function test_firstImmediateThenLatestAtFrameCadence() {
            scrubber.beginPreviewPacing();
            scrubber.previewAt(pointerAt(0.25));
            compare(previews.length, 1,
                    "the first target is submitted immediately");
            fuzzyCompare(previews[0], 25, 0.001);
            fuzzyCompare(scrubber.previewPosition, 25, 0.001,
                         "the visual handle follows the first pointer");

            scrubber.previewAt(pointerAt(0.50));
            scrubber.previewAt(pointerAt(0.75));
            compare(previews.length, 1,
                    "intermediate pointer targets stay coalesced");
            fuzzyCompare(scrubber.previewPosition, 75, 0.001,
                         "the handle follows the newest pointer immediately");
            fuzzyCompare(scrubber.pendingSeek, 75, 0.001,
                         "only the newest target remains pending");

            scrubber.advancePreviewPacer(0.008);
            compare(previews.length, 1,
                    "half a cadence does not submit heavy preview work");
            scrubber.advancePreviewPacer(0.008);
            compare(previews.length, 2,
                    "a full 16 ms cadence submits the newest target once");
            fuzzyCompare(previews[1], 75, 0.001);
            compare(scrubber.pendingSeek, -1);

            scrubber.previewAt(pointerAt(0.75));
            compare(scrubber.pendingSeek, -1,
                    "a stationary pointer never queues a duplicate target");
            scrubber.advancePreviewPacer(0.016);
            compare(previews.length, 2,
                    "a stationary pointer never emits a duplicate target");
        }

        function test_pointerTargetsAreContinuousNotStepQuantized() {
            // Slider.valueAt() rounds through stepSize. Routing pointer motion
            // through it snapped every drag onto five-second stops: the handle
            // did not sit under the pointer and a whole drag produced only a
            // handful of distinct preview targets. Pointer positions between
            // two keyboard steps must resolve to their own distinct values.
            verify(scrubber.stepSize > 0,
                   "the keyboard step is still configured");
            scrubber.beginPreviewPacing();

            const fractions = [0.071, 0.072, 0.073, 0.074];
            const seen = [];
            for (let i = 0; i < fractions.length; ++i) {
                const value = scrubber.valueForPointer(pointerAt(fractions[i]));
                fuzzyCompare(value, fractions[i] * 100, 0.001,
                             "the pointer target interpolates the timeline");
                verify(seen.indexOf(value) === -1,
                       "neighbouring pointer positions stay distinct");
                seen.push(value);
            }

            // A quarter-timeline drag sampled at pointer cadence must produce a
            // distinct target per sample, not one per keyboard step.
            scrubber.previewAt(pointerAt(0.10));
            compare(previews.length, 1);
            let emitted = 1;
            for (let s = 1; s <= 20; ++s) {
                scrubber.previewAt(pointerAt(0.10 + s * 0.25 / 20));
                scrubber.advancePreviewPacer(0.016);
            }
            verify(previews.length >= 20,
                   "a paced quarter-timeline drag emits a target per frame, "
                   + "got " + previews.length);
        }

        function test_fractionalFramesAdaptWithoutBursting() {
            scrubber.beginPreviewPacing();
            scrubber.previewAt(pointerAt(0.10));
            compare(previews.length, 1);

            // Three 144 Hz frames cross one 16 ms cadence. Retaining the
            // fractional remainder lets the following update converge in two
            // frames instead of permanently sampling every third frame.
            scrubber.previewAt(pointerAt(0.20));
            scrubber.advancePreviewPacer(1 / 144);
            scrubber.advancePreviewPacer(1 / 144);
            compare(previews.length, 1);
            scrubber.advancePreviewPacer(1 / 144);
            compare(previews.length, 2);
            fuzzyCompare(previews[1], 20, 0.001);

            scrubber.previewAt(pointerAt(0.30));
            scrubber.advancePreviewPacer(1 / 144);
            compare(previews.length, 2);
            scrubber.advancePreviewPacer(1 / 144);
            compare(previews.length, 3,
                    "the retained remainder adapts toward 60 Hz");
            fuzzyCompare(previews[2], 30, 0.001);

            scrubber.previewAt(pointerAt(0.40));
            scrubber.advancePreviewPacer(0.100);
            compare(previews.length, 4,
                    "a dropped frame still emits at most one latest target");
            fuzzyCompare(previews[3], 40, 0.001);
        }

        function test_returnToSubmittedTargetCancelsPendingDuplicate() {
            scrubber.beginPreviewPacing();
            scrubber.previewAt(pointerAt(0.20));
            scrubber.previewAt(pointerAt(0.80));
            fuzzyCompare(scrubber.pendingSeek, 80, 0.001);
            scrubber.previewAt(pointerAt(0.20));
            compare(scrubber.pendingSeek, -1,
                    "returning to the submitted target cancels queued work");
            scrubber.advancePreviewPacer(0.100);
            compare(previews.length, 1,
                    "the submitted target is not emitted twice");
        }

        function test_releaseAndCancelAlwaysCommitExactVisibleTarget() {
            scrubber.beginPreviewPacing();
            scrubber.previewAt(pointerAt(0.10));
            scrubber.previewAt(pointerAt(0.60));
            compare(previews.length, 1);
            fuzzyCompare(scrubber.pendingSeek, 60, 0.001);

            scrubber.finishScrub(pointerAt(0.90), true);
            compare(previews.length, 1,
                    "release drops the pending approximate preview");
            compare(commits.length, 1,
                    "release emits exactly one authoritative commit");
            fuzzyCompare(commits[0], 90, 0.001);
            fuzzyCompare(scrubber.previewPosition, 90, 0.001,
                         "the committed handle remains under the pointer");
            compare(scrubber.pendingSeek, -1);
            compare(scrubber.phase, "settling",
                    "release stops the pacer and waits for the commit");

            previews = [];
            commits = [];
            scrubber.beginPreviewPacing();
            scrubber.previewAt(pointerAt(0.30));
            scrubber.previewAt(pointerAt(0.70));
            scrubber.finishScrub(0, false);
            compare(previews.length, 1,
                    "cancellation drops the pending approximate preview");
            compare(commits.length, 1,
                    "cancellation emits one authoritative commit");
            fuzzyCompare(commits[0], 70, 0.001,
                         "cancellation commits the last visible handle");
        }

        function test_mediaChangeEndsSettling() {
            scrubber.mediaPosition = 10;
            scrubber.adjustBy(30);
            compare(scrubber.phase, "settling");
            fuzzyCompare(scrubber.displayPosition, 40, 0.001,
                         "a committed seek holds the handle on its target");
            scrubber.source = "file:///other.mp4";
            scrubber.mediaPosition = 0;
            compare(scrubber.phase, "idle",
                    "a seek committed into the previous media is not awaited");
            fuzzyCompare(scrubber.displayPosition, 0, 0.001,
                         "the handle follows the new media at once");
        }

        function test_hoverNamesTheTimeAndItsChapter() {
            const label = findChild(scrubber, "chapterHoverLabel");
            const text = label.children[0];
            scrubber.hoverTimeText = Qt.binding(() => scrubber.hoverSeconds.toFixed(0) + " s");
            verify(!label.visible, "nothing to say until the pointer is on the timeline");
            mouseMove(scrubber, pointerAt(0.25), scrubber.height / 2);
            verify(label.visible, "a file without chapters still names the time");
            compare(text.text, "25 s");
            compare(previews.length + commits.length, 0, "hovering seeks nothing");

            scrubber.chapters = [{ start: 0, title: "Opening" }, { start: 50, title: "Finale" }];
            mouseMove(scrubber, pointerAt(0.75), scrubber.height / 2);
            compare(text.text, "75 s · Finale");

            scrubber.hoverTimeText = "";
            verify(!label.visible, "no time (nothing to seek in), no label");
        }

        property var loops: []
        property var points: []

        function withLoop(start, end) {
            loops = [];
            points = [];
            scrubber.loopStart = start;
            scrubber.loopEnd = end;
            scrubber.hoverTimeText = "0:00";
            scrubber.loopRequested.connect((a, b) => {
                testCase.loops.push([a, b]);
                scrubber.loopStart = a;
                scrubber.loopEnd = b;
            });
            scrubber.loopPointRequested.connect((end, seconds) => testCase.points.push([end, seconds]));
        }

        // Drags from one time on the track to another, in track pixels.
        function dragOn(from, fromOffset, to) {
            const y = scrubber.height / 2;
            mousePress(scrubber, pointerAt(from / 100) + fromOffset, y);
            mouseMove(scrubber, pointerAt(to / 100) + fromOffset, y);
            return () => mouseRelease(scrubber, pointerAt(to / 100) + fromOffset, y);
        }

        function test_dragsALoopEnd() {
            withLoop(20, 60);
            const label = findChild(scrubber, "chapterHoverLabel");
            let release = dragOn(60, 4, 80);
            compare(loops.length, 0, "the owner hears about it when the drag ends");
            verify(label.visible);
            const end = findChild(scrubber, "loopEndHandle");
            fuzzyCompare(end.value, 80, 0.4);
            compare(label.children[0].text, "Loop end " + scrubber.formatLoopTime(end.value), "the time shows while dragging");
            verify(scrubber.loopBusy, "a drag holds the transport up");
            release();
            compare(loops.length, 1);
            fuzzyCompare(loops[0][0], 20, 1e-9);
            fuzzyCompare(loops[0][1], 80, 0.4, "the end lands where it was dropped, not under the pointer's offset");
            dragOn(20, -4, 10)();
            fuzzyCompare(loops[1][0], 10, 0.4);
            compare(loops[1][1], loops[0][1]);
            compare(previews.length + commits.length, 0, "dragging an end seeks nothing");
        }

        function test_aLoopEndStopsAtTheOther() {
            withLoop(20, 60);
            dragOn(60, 4, 5)();
            fuzzyCompare(loops[0][0], 20, 1e-9);
            fuzzyCompare(loops[0][1], 20.1, 1e-6, "an end dragged past the start stops a minimum loop after it");
            // Both grips stay apart and usable on a loop of no width.
            dragOn(20, -6, 90)();
            fuzzyCompare(loops.length, 1, 0, "the start has nowhere to go");
            dragOn(20.1, 6, 50)();
            fuzzyCompare(loops[1][1], 50, 0.2);
            dragOn(20, -4, -30)();
            fuzzyCompare(loops[2][0], 0, 1e-9, "a start stops at the start of the file");
            dragOn(50, 4, 130)();
            fuzzyCompare(loops[3][1], 100, 1e-9, "an end stops at the end of the file");
        }

        function test_elsewhereStillScrubs() {
            withLoop(20, 60);
            for (const [at, offset] of [[20, 3], [60, -3], [40, 0], [20, -14], [60, 14], [5, 0], [95, 0]])
                dragOn(at, offset, at)();
            compare(loops.length, 0);
            compare(commits.length, 7, "inside the band, and past the grips, a press scrubs");
            // Without a loop the grips take nothing.
            scrubber.loopEnd = -1;
            dragOn(60, 4, 70)();
            compare(commits.length, 8);
        }

        // On a long film one grip covers minutes, so a click there still means
        // the time under the pointer. The end is moved only by a drag.
        function test_aClickOnALoopEndSeeks_data() {
            return [{ tag: "end", at: 60, offset: 5, jitter: 0 }, { tag: "start", at: 20, offset: -5, jitter: 0 },
                    { tag: "unsteady hand", at: 60, offset: 5, jitter: 2 }];
        }
        function test_aClickOnALoopEndSeeks(data) {
            withLoop(20, 60);
            const x = pointerAt(data.at / 100) + data.offset, y = scrubber.height / 2;
            mousePress(scrubber, x, y);
            mouseMove(scrubber, x + data.jitter, y);
            mouseRelease(scrubber, x + data.jitter, y);
            compare(loops.length, 0, "a click moves no end");
            compare(commits.length, 1);
            fuzzyCompare(commits[0], scrubber.valueForPointer(x + data.jitter), 0.4, "and seeks to the pointer");
            verify(!scrubber.loopBusy);
        }

        function test_loopTimesAreWrittenToTheTenth() {
            compare(scrubber.formatLoopTime(2.9), "0:02.9");
            compare(scrubber.formatLoopTime(59.96), "1:00.0");
            compare(scrubber.formatLoopTime(3723.5), "1:02:03.5");
        }

        function test_keysAndAssistiveClientsMoveALoopEnd() {
            withLoop(20, 60);
            const start = findChild(scrubber, "loopStartHandle");
            const end = findChild(scrubber, "loopEndHandle");
            end.forceActiveFocus(Qt.TabFocusReason);
            keyClick(Qt.Key_Right);
            fuzzyCompare(scrubber.loopEnd, 60.1, 1e-9);
            keyClick(Qt.Key_Left, Qt.ShiftModifier);
            fuzzyCompare(scrubber.loopEnd, 59.1, 1e-9);
            compare(end.accessibleValueText, "0:59.1");
            compare(start.Accessible.name, "Loop start");
            start.Accessible.increaseAction();
            fuzzyCompare(scrubber.loopStart, 20.1, 1e-9);
            scrubber.loopStart = scrubber.loopEnd - 0.1;
            start.Accessible.increaseAction();
            fuzzyCompare(scrubber.loopStart, scrubber.loopEnd - 0.1, 1e-9, "a step stops at the other end too");
            compare(commits.length, 0, "the timeline's own arrows stay out of it");
        }

        function test_rightClickLoopsFromTheTimeClicked() {
            withLoop(-1, -1);
            const menu = findChild(scrubber, "loopMenu");
            mouseClick(scrubber, pointerAt(0.3), scrubber.height / 2, Qt.RightButton);
            tryVerify(() => menu.opened);
            verify(scrubber.loopBusy);
            compare(commits.length + previews.length, 0, "a right click does not seek");
            verify(!menu.itemAt(2).enabled, "no loop, nothing to clear");
            mouseClick(menu.itemAt(0));
            tryVerify(() => !menu.visible);
            mouseClick(scrubber, pointerAt(0.7), scrubber.height / 2, Qt.RightButton);
            tryVerify(() => menu.opened);
            mouseClick(menu.itemAt(1));
            compare(points.length, 2);
            compare(points[0][0], false);
            fuzzyCompare(points[0][1], 30, 0.4);
            compare(points[1][0], true);
            fuzzyCompare(points[1][1], 70, 0.4);
        }

        function test_settlesWhenPlaybackReachesTheTarget() {
            scrubber.mediaPosition = 10;
            scrubber.adjustBy(30);
            scrubber.mediaPosition = 20;
            compare(scrubber.phase, "settling");
            scrubber.mediaPosition = 40.05;
            compare(scrubber.phase, "idle");
        }
    }
}
