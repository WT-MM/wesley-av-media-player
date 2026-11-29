# WSC (WAM Screen Codec) -- vendored snapshot

Lossless screen-content research codec (near-lossless tiles in v2 streams with
a nonzero near_delta; hardware-HEVC "video regions" in v3 hybrid streams).
This directory is a verbatim snapshot of `research/wsc/rust/` from branch `research/wsc-codec`, commit `392819c9`
(`git archive 392819c9 research/wsc/rust`); it decodes bitstream v1, v2 and v3.
Do not edit it here; resync it from the research branch instead.

- `wsc/` -- the codec (std only, `#![forbid(unsafe_code)]`) and the `wsc` CLI.
- `wsc-ffi/` -- the C ABI, header `wsc-ffi/include/wsc.h`. On macOS it also
  depends on `wsc-vt`, so linking it needs VideoToolbox, CoreMedia, CoreVideo
  and CoreFoundation.
- `wsc-vt/` -- VideoToolbox HEVC for v3 regions (macOS only; FFI boundary).

WAM builds `wsc-ffi` as a static library through `cmake/RustCrate.cmake` only
when configured with `-DWAM_ENABLE_WSC=ON`. Bitstream: `research/wsc/DESIGN.md`
section 4 on the research branch. Playback design: `docs/wsc/PLAYBACK.md`.
