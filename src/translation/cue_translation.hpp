#pragma once

#include "media/subtitle_text.hpp"
#include "translation/translator.hpp"

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace wam {

// Subtitles cut sentences into cues, and a translator given half a sentence
// guesses at the other half. So consecutive cues are joined into whole
// sentences, those are translated, and the result is divided over the same
// cues again. Every cue keeps its times, and none is ever lost.

// What one cue gives to a sentence: all of it, or one speaker's line.
struct CuePart {
  std::size_t cue = 0, line = 0;
  // Columns of text, for its share of the translation.
  std::size_t width = 0;
};

struct CueSentence {
  std::vector<CuePart> parts;
  std::string text;
};

// The sentences of `cues`, in order. A cue without a word in it (music notes,
// numbers, empty markup) is in none of them.
[[nodiscard]] std::vector<CueSentence>
joinCues(const std::vector<media::subtitles::Cue> &cues);

// `text` in `shares.size()` pieces, each about its share of the whole. It is
// cut between words, and between characters in a language written without
// spaces. Text with fewer words than pieces is given whole to every piece.
[[nodiscard]] std::vector<std::string>
divideText(std::string_view text, const std::vector<std::size_t> &shares);

// A cue too long for two lines as several, each shown for its share of the
// time. Whisper puts whole paragraphs into one cue when it translates.
[[nodiscard]] std::vector<media::subtitles::Cue> splitCue(const media::subtitles::Cue &cue);

struct CueTranslation {
  // What went wrong; empty after success or cancel.
  std::string error;
  // Lines the translator gave nothing for. They keep their own text.
  std::size_t left = 0;
};

// Translates `cues` in place, nearest the playhead first. `publish` is given
// the cues and how much is done (0 to 1) after every batch; those still to come
// keep their own text.
[[nodiscard]] CueTranslation translateCues(
    std::vector<media::subtitles::Cue> &cues, const std::string &from,
    const std::string &to, Translator &translator,
    const detail::CancellationFlag &cancellation,
    const std::function<double()> &playhead,
    const std::function<void(const std::vector<media::subtitles::Cue> &, double)> &publish);

} // namespace wam
