# App core: the comparison

## Criteria. Written 2027-01-01 21:55, before I read anything of the Blood route's C++ or its numbers

Columns: **A** my version, frozen at 8c2a08fe; **A+** the same with after-freeze.patch; **B** the Blood
route's C++. A is judged by its own harness (eb90377d, 147 scenes) and, with the patch, by the last one.
Names stay A and B for whoever judges by reading, so that nobody knows whose is whose.

1. **Right (must be met, decides nothing by itself).** Every scene; 1,000,000 walks of 90 steps and 400 of
   3,000; every order of a few events in a small world; A+ and B answer alike on 100,000 walks.
2. **Faults on the way.** Found by: reading, scenes, walks, the model check, each other. A fault that was in
   the contract counts once, as found by who found it, and against nobody (the lost seek: by the model check).
3. **What holds a rule.** For each of the 67 rules one of: *type* (breaking it does not compile, or the
   wrong state has no form), *one function* (it is decided in one place that every event passes), *tests
   only* (several places have to remember it). Judged by one agent who wrote neither, for A+ and B.
4. **Size.** Lines and tokens by count_lines.py without the seam and PlayQueue; number of types and
   functions; the largest function; functions over 40 lines.
5. **How hard a change is.** The feature below, built in both from this text alone. Lines changed, functions
   touched, places that have to remember it, and what the scenes and walks find in the first version that
   its author calls done.
6. **Cost.** One event through the seam (`cost`, both in one run); the state at rest and at its peak over
   one walk of 3,000 steps; object code; a clean build, and a rebuild after one changed line. The commands
   are those in LOG.md on arch/app-core-blood.

**How it is decided.** 1 is a door: who does not pass it is mended first. Then 3 and 5 weigh most, because
this core is for fewer mistakes, not for speed. Then 4. 6 only counts where one is twice the other *and*
somebody would notice: an event over 5 us, a state over 1 MB, a rebuild over 2 s longer. If 3, 4 and 5 do
not point the same way, the smaller one wins. Either way the better ideas of the other go in, each as its
own commit, and every one has to make the winner smaller or move a rule up in 3.

## The feature: stop after this file

`event::StopAfter { on: bool }`, and `stop_after: bool` in the view's file. While it is on, the end of the
file stops it, whatever the queue, its repeat mode and `at_end` say.
- It belongs to the file: `Open`, `Close` and `Failed` end it. A re-opening, a takeover and a playlist's
  next entry keep it. Without a file the event does nothing.
- A loop with both ends still comes first. `repeat` in the settings is false while it is on.
- When it has stopped the file it is off again: Play after that plays to the end and goes on as before.
- It does not wait: a folder's list that comes after such an end does not make the queue go on (rule 46).
- Turning it off before the end leaves everything as if it had never been on. It is not remembered.

I add its scenes and walks to the harness before either version is changed.
