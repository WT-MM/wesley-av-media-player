#pragma once

// Edit interchange: the cuts of a timeline as a CMX3600 edit decision list
// or as Final Cut Pro XML (FCPXML 1.10), and back. Qt-free, like the model.
//
// What travels: clips (source, in/out, position) on V1 and A1 for an EDL --
// with V1 cross-dissolves as `D` events -- and on every track for FCPXML
// (upper video and audio as connected lanes). Effects, keyframes, speed,
// titles and links do not: both formats would need per-application
// extensions to say them, so a round trip keeps the cut and nothing else.

#include "editor/timeline.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace wam::editor {

[[nodiscard]] std::string toEdl(const Timeline& timeline, const std::string& title);
// Reads an EDL's events into a timeline at `rate`, resolving each event's
// source by its `* FROM CLIP NAME:` (matched against the file names of
// `bin`'s media, which are copied in); events whose source is not found are
// skipped and counted in `missing`.
[[nodiscard]] std::optional<Timeline> fromEdl(std::string_view text, const Timeline& bin, FrameRate rate,
                                              int* missing = nullptr, std::string* error = nullptr);

[[nodiscard]] std::string toFcpxml(const Timeline& timeline, const std::string& title);
// Reads FCPXML written by toFcpxml (or of the same shape: a spine of
// asset-clips and gaps, connected clips with lanes); sources are the
// assets' file URLs, matched against `bin` by path or added as new media
// with the asset's duration.
[[nodiscard]] std::optional<Timeline> fromFcpxml(std::string_view text, const Timeline& bin,
                                                 std::string* error = nullptr);

}  // namespace wam::editor
