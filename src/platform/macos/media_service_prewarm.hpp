#pragma once

namespace wam::macos {

// The first VTDecompressionSession and the first default-output AudioUnit a
// process creates each pay a one-time system cost -- the decoder XPC service
// connection and codec plugin load (~70-90 ms), and the audio HAL client
// (~45-55 ms) -- that the second creation does not (~1 ms each, measured on
// M-series macOS 26). A launch with media spends that on the open's critical
// path, after QML has loaded. prewarmMediaServices() pays it instead on two
// background queues while Qt initializes: it creates and immediately discards
// a 64x64 H.264 decoder session (which also warms HEVC: the service is
// shared) and an initialized, never-started output unit. Nothing is decoded
// and no audio is produced.
//
// Idempotent; call when a launch is known to carry media. On by default only
// with WAM_SCENEGRAPH_API=metal, where it moves first frame (measured); under
// OpenGL Qt's main-thread GL initialization hides it. WAM_MEDIA_PREWARM=1/0
// forces it on/off.
void prewarmMediaServices() noexcept;

// Waits (bounded) for a started warm-up to finish, so no system call is in
// flight while the process tears down. No-op if none was started.
void finishMediaServicePrewarm() noexcept;

}  // namespace wam::macos
