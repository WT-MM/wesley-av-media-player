# WSC (WAM Screen Codec) -- vendored snapshot

Lossless (and, in v2 with a nonzero near_delta, near-lossless) screen-content
research codec. This directory is a verbatim snapshot of `research/wsc/rust/`
from branch `research/wsc-codec`, commit `7170526`
(`git archive 7170526 research/wsc/rust`); it decodes bitstream v1 and v2.
Do not edit it here; resync it from the research branch instead.

- `wsc/` -- the codec (std only, `#![forbid(unsafe_code)]`) and the `wsc` CLI.
- `wsc-ffi/` -- the C ABI, header `wsc-ffi/include/wsc.h`.

WAM builds `wsc-ffi` as a static library through `cmake/RustCrate.cmake` only
when configured with `-DWAM_ENABLE_WSC=ON`. Bitstream: `research/wsc/DESIGN.md`
section 4 on the research branch. Playback design: `docs/wsc/PLAYBACK.md`.
