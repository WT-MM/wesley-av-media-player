#pragma once

// Edit interchange: a timeline as a CMX3600 edit decision list or as Final
// Cut Pro XML (FCPXML 1.10), and back. Qt-free, like the model.
//
// EDL: V1 and A1 cuts, and V1 dissolves as `D` events. Nothing else.
//
// FCPXML: every track (V1 is the spine; upper video and audio tracks are
// clips anchored to the spine item under them, lanes 1, 2... and -1,
// -2...), and, in FCPXML's own terms:
//   speed            <timeMap> with two linear <timept>s
//   position, scale  <adjust-transform position= scale=> (position in
//                    percent of the frame height, +y up, as the DTD says)
//   opacity          <adjust-blend amount=>
//   gain, fades      <adjust-volume amount="..dB"> with <fadeIn>/<fadeOut>
//                    (a title's fades are on its adjust-blend instead)
//   keyframes        <param><keyframeAnimation> on those, at the clip's
//                    local time, curve="linear", interp="ease" when eased
//   titles           <title> on the Basic Title effect with <text> and a
//                    <text-style-def> (font, size, colour, alignment) and a
//                    Position param for top / middle / bottom
// Links are not written: an import links a picture and a sound of one
// source that line up exactly, which is what a link is.
//
// Everything else is reported, not silently lost: export and import fill a
// `dropped` list ("2 clip(s) with effects (colour, crop)", "1 unknown
// element(s) (<foo>)"), each line a count and what it was.

#include "editor/timeline.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wam::editor {

using Dropped = std::vector<std::string>;

[[nodiscard]] std::string toEdl(const Timeline& timeline, const std::string& title, Dropped* dropped = nullptr);
// Reads an EDL's events into a timeline at `rate`, resolving each event's
// source by its `* FROM CLIP NAME:` (matched against the file names of
// `bin`'s media, which are copied in); events whose source is not found are
// skipped and listed in `dropped`.
[[nodiscard]] std::optional<Timeline> fromEdl(std::string_view text, const Timeline& bin, FrameRate rate,
                                              Dropped* dropped = nullptr, std::string* error = nullptr);

[[nodiscard]] std::string toFcpxml(const Timeline& timeline, const std::string& title, Dropped* dropped = nullptr);
// Reads the first project of an FCPXML document: spine items (asset-clips,
// titles, gaps) and the asset-clips and titles anchored to them; sources
// are the assets' file URLs, matched against `bin` by path or added as new
// media with the asset's duration.
[[nodiscard]] std::optional<Timeline> fromFcpxml(std::string_view text, const Timeline& bin,
                                                 Dropped* dropped = nullptr, std::string* error = nullptr);

}  // namespace wam::editor
