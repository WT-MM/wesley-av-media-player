# Rules for a module trial

Every arm follows these, whatever it is written in. `CONTRACT.md` of the module
says what to build and sets the budgets; this file says how.

## Ownership
1. Every buffer has one owner, visible in a type or a parameter. Everyone else
   borrows it for the length of one call, or until a moment the interface names.
2. No reference counting, no shared ownership, no owning pointer inside a loop.
3. No allocation. The caller gives the memory; its size is known at build time.
4. No global or static state, and no state in a file, a lock or a thread.

## Data
5. Read a window, decode from it. Never one read per field, never the same byte
   twice because the code lost it. Bytes read on speculation may fail silently.
6. Hand out views and numbers, not copies. A view says when it ends. No copy of
   file bytes other than the read itself, and no large value passed by copy.
7. Work follows the bytes that matter: skip by stated size, visit nothing twice,
   and do nothing per item that could be done once.
8. Keep what is used together together, and keep hot state small.

## Failure
9. An error is a typed value with a reason, returned where it happens and
   handled by every caller. No exceptions, no message strings, no "false".
10. No input makes it panic, trap, loop or overflow. A number from outside is
    checked against what remains before it is added, multiplied or indexed with.
11. Nothing is refused without a stated reason, and nothing is silently cut off.

## Hidden things
12. No clock, environment, locale, file, log, random number or thread. Whatever
    the module uses is a parameter, and what it costs shows in the interface.

## Shape
13. Make wrong states impossible to write down instead of checking for them.
14. Each fact is decoded in one place. No second copy of a rule.
15. No option, parameter, type or generality without a caller today.
16. Comments say why. No history, no praise, no restating the code.

## C++ arms
17. C++20 as the app builds it: clean with -Wall -Wextra -Wpedantic in Clang and
    GCC. No compiler extensions, no C++23 library (libstdc++ and Apple's libc++
    lag), every header included for what is used from it.
18. Builds on Windows with MSYS2 GCC: no POSIX call, and no name that windows.h
    defines away (`near`, `far`, `small`, `min`, `max`, `interface`, `ERROR`).
19. ASan and UBSan stay quiet over the whole corpus and the fuzz target.
20. The app's own types at the edge: `SeekableByteReader`, `CancellationToken`.

## Fair play
21. An arm sees this file, its CONTRACT.md, the seam, the harness output and
    today's code. It does not see another arm, its notes or its numbers.
22. The harness is not changed for an arm. A mistake in it or in the contract is
    reported, fixed for everyone, and every arm is measured again.
23. What decides, in order: no difference from the oracle; within every budget;
    instructions and cycles with the kernel's share; own instructions; code size
    by `harness/count_lines.py`; and how it reads to someone who did not write it.
