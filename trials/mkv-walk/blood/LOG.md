# What Blood 0.0.30 said about the walk, and what was done

Numbers are from `blood profile` on a loop of 1 event, 3 Blocks and 0.74 reads; they
include the C stand-in for the file.

| when | Blood | what changed |
|---|---|---|
| first check | `unhandled_failure` x3: a last expression that can fail has no `?` | three `?` |
| ownership rules | nothing, in any version | nothing |
| lint, version 1 | nothing | nothing |
| `--alloc`, every version | 0 allocations, 0 buffer copies | nothing |
| `--lines`, version 1 | 58% of samples under `vint`, 37% under `need`; 1,828 instructions | the design: pure decoders over a piece, one fetch. 1,350 |
| `--static` | 13 overflow traps left in `mkw_next`, 400 bytes of frame | nothing: checks are wanted here |
| `--lines`, version 2 | 33% in the track lookup, a two-entry loop | tried `@inline` and one error type instead of two: no change in the count. Results come back through memory and are read in parts. Left; the one error type stayed because a decoder can then not say Io or Cancelled |
| lint, version 3 | `unmarked_copy`: `Piece` holds only values that copy | `@derive(Copy)` |
| `@budget(max_heap_allocs: 0, max_buffer_copies: 0)` on `State.next` | never trips in the check or the fuzz run; 55 instructions per event | kept. Proved to trip with a `Vec` added on purpose: 47,139 differences |
| runtime traps | none, in any run | nothing |

Refused outside the walk, in the driver for the profiler:
- A `@c_fn` function cannot be used as a value, so Blood could not hand its own
  callbacks to the exports. The driver is C.
- `std.mem.zeroed` does not exist; a catch arm cannot name variants and raise them again.

The harness counts one allocation for each thread that calls the library. It is not the
walk: 1,712 bytes are the thread-local variables of Blood's runtime (1,704, by `otool`)
and dyld's header, allocated by dyld when an export first touches them. Every export
touches them, to turn a trap into the result 0. That wrapper is about 120 instructions,
13 thread-local lookups and a setjmp for each event.

Found by the harness and not by Blood: a skipped BlockGroup left its reference count
in the next event (version 1), and the status was not repeated after a cancelled read.
