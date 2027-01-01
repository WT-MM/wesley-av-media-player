#include "translation/cue_translation.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>

namespace wam {
namespace {

using media::subtitles::Cue;

// A sentence longer than this is cut: speech recognised without punctuation
// would otherwise be one sentence from start to end.
constexpr std::size_t kMaximumParts = 8;
constexpr std::size_t kMaximumBytes = 1000;
// A longer silence ends a sentence, whatever its punctuation.
constexpr std::int64_t kMaximumPause = 3'000'000'000;
// Columns a line of subtitles may have before a wrapped cue is wrapped again.
constexpr std::size_t kLineColumns = 42;
// What fits two such lines, not counting the spaces.
constexpr std::size_t kCueColumns = 70;

struct Character {
  char32_t code = 0;
  std::size_t at = 0, size = 1;
};

// Invalid bytes come out as themselves, one at a time, so nothing is lost.
std::vector<Character> characters(std::string_view text) {
  std::vector<Character> out;
  out.reserve(text.size());
  for (std::size_t at = 0; at < text.size();) {
    const auto lead = static_cast<unsigned char>(text[at]);
    std::size_t size = lead < 0x80 ? 1 : lead >> 5 == 6 ? 2 : lead >> 4 == 14 ? 3 : lead >> 3 == 30 ? 4 : 1;
    char32_t code = size == 1 ? lead : lead & (0xffu >> (size + 1));
    if (at + size > text.size())
      size = 1;
    for (std::size_t i = 1; i < size; ++i) {
      const auto next = static_cast<unsigned char>(text[at + i]);
      if (next >> 6 != 2) {
        size = 1;
        code = lead;
        break;
      }
      code = code << 6 | (next & 0x3f);
    }
    out.push_back({code, at, size});
    at += size;
  }
  return out;
}

template <std::size_t Size>
bool oneOf(char32_t code, const std::array<std::pair<char32_t, char32_t>, Size> &ranges) {
  return std::any_of(ranges.begin(), ranges.end(),
                     [&](const auto &range) { return code >= range.first && code <= range.second; });
}

bool isSpace(char32_t code) { return code <= 0x20 || code == 0xa0 || code == 0x3000; }

// A letter of some script: no punctuation, digit, symbol, emoji or joiner.
bool isLetter(char32_t code) {
  if (code < 0x80)
    return (code | 0x20) >= 'a' && (code | 0x20) <= 'z';
  return !oneOf(code, std::array<std::pair<char32_t, char32_t>, 7>{{
                          {0x80, 0xbf}, {0xd7, 0xd7}, {0xf7, 0xf7}, {0x2000, 0x2bff},
                          {0x3000, 0x3004}, {0x3008, 0x303f}, {0xe000, 0x1ffff}}}) ||
         oneOf(code, std::array<std::pair<char32_t, char32_t>, 4>{{
                         {0xf900, 0xfaff}, {0xfb1d, 0xfdff}, {0xfe70, 0xfefc}, {0xff66, 0xffdc}}});
}

bool hasWords(std::string_view text) {
  const auto all = characters(text);
  return std::any_of(all.begin(), all.end(), [](const auto &each) { return isLetter(each.code); });
}

// Scripts written without spaces between words: Thai, Lao, Burmese, Khmer,
// kana and Chinese characters.
bool isUnspaced(char32_t code) {
  return oneOf(code, std::array<std::pair<char32_t, char32_t>, 7>{{
                         {0xe00, 0xeff}, {0x1000, 0x109f}, {0x1780, 0x17ff}, {0x3040, 0x30ff},
                         {0x3400, 0x9fff}, {0xf900, 0xfaff}, {0x20000, 0x3ffff}}});
}

// Takes two columns.
bool isWide(char32_t code) {
  return oneOf(code, std::array<std::pair<char32_t, char32_t>, 4>{{
                         {0x1100, 0x115f}, {0x2e80, 0xa4cf}, {0xac00, 0xd7a3}, {0xff00, 0xff60}}}) ||
         code >= 0x1f000;
}

// Belongs to the character before it: combining marks, Thai and Lao vowels
// and tones, variation selectors, joiners, skin tones, closing punctuation.
bool staysWithPrevious(char32_t code) {
  return oneOf(code, std::array<std::pair<char32_t, char32_t>, 19>{{
                         {0x300, 0x36f}, {0xe2f, 0xe3a}, {0xe45, 0xe4e}, {0xeb0, 0xebc}, {0xec6, 0xecd},
                         {0x102b, 0x103e}, {0x17b6, 0x17d3}, {0x200c, 0x200d}, {0x2019, 0x2019},
                         {0x201d, 0x201d}, {0x2026, 0x2026}, {0x3001, 0x3002}, {0x3005, 0x3005},
                         {0x3009, 0x3009}, {0x300b, 0x300b}, {0x300d, 0x300d}, {0x300f, 0x300f},
                         {0xfe00, 0xfe0f}, {0x1f3fb, 0x1f3ff}}}) ||
         code == 0xff01 || code == 0xff0c || code == 0xff1f || code == 0xff1a || code == 0xff1b ||
         code == 0xff09 || code == 0x30fc || code == 0x3011 || (code < 0x80 && std::string_view(".,!?:;)]}%'\"").find(static_cast<char>(code)) != std::string_view::npos);
}

// Leads the character after it: Thai and Lao leading vowels, a joiner, opening
// brackets.
bool staysWithNext(char32_t code) {
  return (code >= 0xe40 && code <= 0xe44) || (code >= 0xec0 && code <= 0xec4) || code == 0x200d ||
         code == 0x3008 || code == 0x300a || code == 0x300c || code == 0x300e || code == 0xff08 ||
         code == 0x3010 || code == '(' || code == '[';
}

bool endsSentence(char32_t code) {
  return code == '.' || code == '!' || code == '?' || code == 0x2026 || code == 0x3002 ||
         code == 0xff01 || code == 0xff1f || code == 0xff0e || code == 0x61f || code == 0x6d4 ||
         code == 0x964 || code == 0x965 || code == 0x203c || code == 0x2049;
}

bool isNote(char32_t code) { return code >= 0x2669 && code <= 0x266f; }
bool isDash(char32_t code) {
  return code == '-' || (code >= 0x2010 && code <= 0x2015) || code == 0x2212;
}

std::size_t columns(std::string_view text) {
  std::size_t width = 0;
  for (const auto &each : characters(text))
    width += isSpace(each.code) ? 0 : isWide(each.code) ? 2 : 1;
  return width;
}

struct Line {
  std::string before, text, after;
  bool dash = false, note = false;
  // Put together from several lines.
  bool wrapped = false;
};

// A line without its speaker's dash and its music notes.
Line strip(std::string_view raw) {
  const auto all = characters(raw);
  Line line;
  std::size_t first = 0, last = all.size();
  bool spoke = false;
  for (; first < last; ++first) {
    const char32_t code = all[first].code;
    if (isNote(code))
      line.note = true;
    else if (isDash(code) && !spoke)
      line.dash = spoke = true;
    else if (!isSpace(code))
      break;
  }
  for (; last > first && (isNote(all[last - 1].code) || isSpace(all[last - 1].code)); --last)
    line.note |= isNote(all[last - 1].code);
  const auto begin = first < all.size() ? all[first].at : raw.size();
  const auto end = last > first ? all[last - 1].at + all[last - 1].size : begin;
  line.before = raw.substr(0, begin);
  line.text = raw.substr(begin, end - begin);
  line.after = raw.substr(end);
  return line;
}

// What a cue is translated as: one line for all of it, or one for each speaker.
std::vector<Line> speakers(std::string_view text) {
  std::vector<Line> lines;
  for (std::size_t at = 0; at <= text.size();) {
    const auto end = std::min(text.find('\n', at), text.size());
    Line line = strip(text.substr(at, end - at));
    at = end + 1;
    if (lines.empty() || line.dash) {
      lines.push_back(std::move(line));
      continue;
    }
    Line &whole = lines.back();
    whole.text += (whole.text.empty() || line.text.empty() ? "" : " ") + line.text;
    whole.after = line.after;
    whole.note |= line.note;
    whole.wrapped = true;
  }
  return lines;
}

// "..." and "…" may only trail off: the sentence goes on when the next line
// starts with one too, or in lower case.
bool goesOn(std::string_view text, std::string_view next) {
  const bool trails = text.ends_with("...") || text.ends_with("…");
  return trails && (next.starts_with("...") || next.starts_with("…") ||
                    (!next.empty() && next.front() >= 'a' && next.front() <= 'z'));
}

bool isWhole(std::string_view text) {
  const auto all = characters(text);
  // A closing quote or bracket may follow the full stop.
  for (auto each = all.rbegin(); each != all.rend(); ++each) {
    if (endsSentence(each->code))
      return true;
    if (isLetter(each->code) || isSpace(each->code) || (each->code >= '0' && each->code <= '9'))
      return false;
  }
  return false;
}

} // namespace

std::vector<CueSentence> joinCues(const std::vector<Cue> &cues) {
  std::vector<CueSentence> sentences;
  CueSentence open;
  std::int64_t open_end = 0;
  const auto close = [&] {
    if (!open.parts.empty())
      sentences.push_back(std::move(open));
    open = {};
  };
  for (std::size_t cue = 0; cue < cues.size(); ++cue) {
    const auto lines = speakers(cues[cue].text);
    for (std::size_t index = 0; index < lines.size(); ++index) {
      const Line &line = lines[index];
      if (!hasWords(line.text)) {
        close();
        continue;
      }
      // A speaker's line, or a sung one, starts a sentence of its own.
      if (line.dash || line.note || cues[cue].startNanoseconds - open_end > kMaximumPause ||
          open.parts.size() >= kMaximumParts || open.text.size() + line.text.size() > kMaximumBytes ||
          (isWhole(open.text) && !goesOn(open.text, line.text)))
        close();
      if (!open.text.empty() && !(isUnspaced(characters(open.text).back().code) &&
                                  isUnspaced(characters(line.text).front().code)))
        open.text += ' ';
      open.text += line.text;
      open.parts.push_back({cue, index, std::max<std::size_t>(columns(line.text), 1)});
      open_end = cues[cue].endNanoseconds;
      if (line.note)
        close();
    }
  }
  close();
  return sentences;
}

std::vector<std::string> divideText(std::string_view text, const std::vector<std::size_t> &shares) {
  const auto trim = [](std::string_view piece) {
    while (!piece.empty() && isSpace(static_cast<unsigned char>(piece.front())))
      piece.remove_prefix(1);
    while (!piece.empty() && isSpace(static_cast<unsigned char>(piece.back())))
      piece.remove_suffix(1);
    return std::string(piece);
  };
  if (shares.size() < 2)
    return std::vector<std::string>(shares.size(), trim(text));

  // Where it may be cut, and how many columns come before each place.
  struct Cut {
    std::size_t at;
    double column;
    bool pause; // after a comma or a full stop, where a reader rests
  };
  const auto all = characters(text);
  std::vector<Cut> cuts;
  double column = 0;
  for (std::size_t i = 0; i < all.size(); ++i) {
    const char32_t code = all[i].code;
    if (i > 0 && column > 0) {
      const char32_t previous = all[i - 1].code;
      const bool word = isSpace(previous) && !isSpace(code);
      const bool character = !isSpace(previous) && !isSpace(code) &&
                             (isUnspaced(previous) || isUnspaced(code)) &&
                             !staysWithPrevious(code) && !staysWithNext(previous);
      if (word || character) {
        const char32_t last = word && i > 1 ? all[i - 2].code : previous;
        cuts.push_back({all[i].at, column, endsSentence(last) || last == ',' || last == ';' || last == ':' ||
                                               last == 0x3001 || last == 0xff0c || last == 0x60c});
      }
    }
    column += isSpace(code) ? 0 : isWide(code) ? 2 : 1;
  }
  const std::size_t needed = shares.size() - 1;
  if (cuts.size() < needed)
    return std::vector<std::string>(shares.size(), trim(text));

  const double total = static_cast<double>(std::max<std::size_t>(
      std::accumulate(shares.begin(), shares.end(), std::size_t{0}), 1));
  std::vector<std::string> pieces;
  std::size_t from = 0, next = 0;
  double share = 0;
  for (std::size_t piece = 0; piece < needed; ++piece) {
    share += static_cast<double>(shares[piece]);
    const double wanted = column * share / total;
    // The nearest place that leaves one for each piece to come; a pause may be
    // three times as far.
    const std::size_t limit = cuts.size() - (needed - piece - 1);
    std::size_t best = next;
    double distance = std::numeric_limits<double>::infinity();
    for (std::size_t i = next; i < limit; ++i) {
      const double away = std::abs(cuts[i].column - wanted) / (cuts[i].pause ? 3.0 : 1.0);
      if (away < distance) {
        distance = away;
        best = i;
      } else if (cuts[i].column > wanted && (cuts[i].column - wanted) / 3.0 > distance) {
        break;
      }
    }
    pieces.push_back(trim(text.substr(from, cuts[best].at - from)));
    from = cuts[best].at;
    next = best + 1;
  }
  pieces.push_back(trim(text.substr(from)));
  return pieces;
}

std::vector<Cue> splitCue(const Cue &cue) {
  const std::size_t width = columns(cue.text);
  const auto pieces = divideText(cue.text, std::vector<std::size_t>((width + kCueColumns - 1) / kCueColumns, 1));
  if (pieces.size() < 2 || pieces[0] == pieces[1])
    return {cue};
  std::vector<Cue> parts;
  const auto length = static_cast<double>(cue.endNanoseconds - cue.startNanoseconds);
  std::size_t shown = 0;
  for (const auto &piece : pieces) {
    const auto start = parts.empty() ? cue.startNanoseconds : parts.back().endNanoseconds;
    shown += columns(piece);
    parts.push_back({start, cue.startNanoseconds + static_cast<std::int64_t>(
                                length * static_cast<double>(shown) / static_cast<double>(width)), piece});
  }
  parts.back().endNanoseconds = cue.endNanoseconds;
  return parts;
}

CueTranslation translateCues(std::vector<Cue> &cues, const std::string &from, const std::string &to,
                          Translator &translator, const detail::CancellationFlag &cancellation,
                          const std::function<double()> &playhead,
                          const std::function<void(const std::vector<Cue> &, double)> &publish) {
  auto waiting = joinCues(cues);
  const std::size_t all = waiting.size();
  std::size_t left = 0, made = 0;
  // Each cue's lines as they stand: a cue of several speakers is put together
  // again from them.
  std::vector<std::vector<Line>> written;
  written.reserve(cues.size());
  for (const auto &cue : cues)
    written.push_back(speakers(cue.text));

  // The first batches are small, so what is on screen is translated at once;
  // later ones grow with the file, which bounds the copies made for publish.
  std::size_t batch = 4;
  while (!waiting.empty() && !cancellation.requested()) {
    const auto now = static_cast<std::int64_t>((playhead ? playhead() : 0.0) * 1e9);
    const auto distance = [&](const CueSentence &sentence) {
      const auto start = cues[sentence.parts.front().cue].startNanoseconds;
      const auto end = cues[sentence.parts.back().cue].endNanoseconds;
      return start > now ? start - now : end < now ? 2 * (now - end) : 0; // What is ahead is seen sooner.
    };
    const std::size_t count = std::min(batch, waiting.size());
    std::partial_sort(waiting.begin(), waiting.begin() + static_cast<std::ptrdiff_t>(count), waiting.end(),
                      [&](const auto &a, const auto &b) {
                        const auto left = distance(a), right = distance(b);
                        return left != right ? left < right : a.parts.front().cue < b.parts.front().cue;
                      });
    std::vector<std::string> texts;
    for (std::size_t i = 0; i < count; ++i)
      texts.push_back(waiting[i].text);
    const auto result = translator.translate(texts, from, to, cancellation);
    if (cancellation.requested())
      return {};
    if (!result.error.empty() || result.texts.size() != count)
      return {result.error.empty() ? "The translation was incomplete." : result.error};
    for (std::size_t i = 0; i < count; ++i) {
      const auto &parts = waiting[i].parts;
      if (columns(result.texts[i]) == 0) {
        left += parts.size(); // Its own text is better than none.
        continue;
      }
      made += parts.size();
      std::vector<std::size_t> shares;
      for (const auto &part : parts)
        shares.push_back(part.width);
      const auto pieces = divideText(result.texts[i], shares);
      for (std::size_t p = 0; p < parts.size(); ++p) {
        auto &lines = written[parts[p].cue];
        Line &line = lines[parts[p].line];
        line.text = pieces[p];
        if (line.wrapped && columns(line.text) > kLineColumns) {
          const auto halves = divideText(line.text, {1, 1});
          if (halves[0] != halves[1])
            line.text = halves[0] + "\n" + halves[1];
        }
        std::string &text = cues[parts[p].cue].text;
        text.clear();
        for (const Line &each : lines)
          text += (text.empty() ? "" : "\n") + each.before + each.text + each.after;
      }
    }
    waiting.erase(waiting.begin(), waiting.begin() + static_cast<std::ptrdiff_t>(count));
    batch = std::max<std::size_t>(16, all / 100);
    publish(cues, 1.0 - static_cast<double>(waiting.size()) / static_cast<double>(all));
  }
  if (left > 0 && made == 0)
    return {"Nothing came back for any line."};
  return {{}, left};
}

} // namespace wam
