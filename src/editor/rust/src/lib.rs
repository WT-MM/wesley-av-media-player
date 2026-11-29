//! Low-level compute for WAM's timeline editor, behind a narrow C ABI
//! (`include/wam_editor_core.h`, implemented in [`ffi`]).
//!
//! Every module but `ffi` forbids `unsafe`; `ffi` is the one place raw
//! pointers from C++ become slices, and it checks every one of them first.
#![deny(unsafe_code)]

pub mod cache;
pub mod color;
mod ffi;
pub mod history;
pub mod keys;
pub mod mix;
pub mod peaks;
pub mod threepoint;
pub mod view;
pub mod waveform;
