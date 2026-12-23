#include "media/chapters.hpp"

#include <algorithm>
#include <cmath>

namespace wam::media::chapters {
namespace {

constexpr char32_t kReplacement{0xFFFD};

void appendUtf8(std::string* out, char32_t c) {
  if (c < 0x80) {
    out->push_back(static_cast<char>(c));
  } else if (c < 0x800) {
    out->push_back(static_cast<char>(0xC0 | (c >> 6)));
    out->push_back(static_cast<char>(0x80 | (c & 0x3F)));
  } else if (c < 0x10000) {
    out->push_back(static_cast<char>(0xE0 | (c >> 12)));
    out->push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (c & 0x3F)));
  } else {
    out->push_back(static_cast<char>(0xF0 | (c >> 18)));
    out->push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (c & 0x3F)));
  }
}

// One decoded code point, or kReplacement for an invalid sequence (overlong,
// surrogate, past U+10FFFF, truncated). Always consumes at least one byte.
char32_t decodeUtf8(std::string_view s, std::size_t* i) {
  const auto byte = [&s](std::size_t k) {
    return static_cast<unsigned char>(s[k]);
  };
  const unsigned char lead = byte(*i);
  ++*i;
  if (lead < 0x80) return lead;
  int extra = 0;
  char32_t c = 0;
  char32_t minimum = 0;
  if ((lead & 0xE0) == 0xC0) {
    extra = 1, c = lead & 0x1F, minimum = 0x80;
  } else if ((lead & 0xF0) == 0xE0) {
    extra = 2, c = lead & 0x0F, minimum = 0x800;
  } else if ((lead & 0xF8) == 0xF0) {
    extra = 3, c = lead & 0x07, minimum = 0x10000;
  } else {
    return kReplacement;
  }
  for (int k = 0; k < extra; ++k) {
    if (*i >= s.size() || (byte(*i) & 0xC0) != 0x80) return kReplacement;
    c = (c << 6) | (byte(*i) & 0x3F);
    ++*i;
  }
  if (c < minimum || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF))
    return kReplacement;
  return c;
}

std::vector<char32_t> decode(std::string_view bytes) {
  std::vector<char32_t> out;
  const bool big = bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFE &&
                   static_cast<unsigned char>(bytes[1]) == 0xFF;
  const bool little = bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF &&
                      static_cast<unsigned char>(bytes[1]) == 0xFE;
  if (big || little) {
    const auto unit = [&bytes, big](std::size_t k) -> char32_t {
      const auto a = static_cast<unsigned char>(bytes[k]);
      const auto b = static_cast<unsigned char>(bytes[k + 1]);
      return big ? char32_t((a << 8) | b) : char32_t((b << 8) | a);
    };
    for (std::size_t k = 2; k + 1 < bytes.size(); k += 2) {
      char32_t c = unit(k);
      if (c >= 0xD800 && c <= 0xDBFF && k + 3 < bytes.size()) {
        const char32_t low = unit(k + 2);
        if (low >= 0xDC00 && low <= 0xDFFF) {
          c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
          k += 2;
        } else {
          c = kReplacement;
        }
      } else if (c >= 0xD800 && c <= 0xDFFF) {
        c = kReplacement;
      }
      if (c == 0) return out;
      out.push_back(c);
    }
    // A dangling odd byte, only when no NUL ended the string first.
    if (bytes.size() % 2 != 0) out.push_back(kReplacement);
    return out;
  }
  std::size_t i = 0;
  if (bytes.size() >= 3 && bytes.substr(0, 3) == "\xEF\xBB\xBF") i = 3;
  while (i < bytes.size()) {
    const char32_t c = decodeUtf8(bytes, &i);
    // NUL ends the string: trailing padding is legal in both containers.
    if (c == 0) break;
    out.push_back(c);
  }
  return out;
}

}  // namespace

std::string sanitizeTitle(std::string_view bytes) {
  std::vector<char32_t> points = decode(bytes);
  for (char32_t& c : points) {
    if (c < 0x20 || c == 0x7F || (c >= 0x80 && c <= 0x9F)) c = U' ';
  }
  const auto blank = [](char32_t c) { return c == U' '; };
  const auto first = std::find_if_not(points.begin(), points.end(), blank);
  const auto last = std::find_if_not(points.rbegin(), points.rend(), blank).base();
  std::string out;
  for (auto it = first; it < last; ++it) {
    std::string one;
    appendUtf8(&one, *it);
    if (out.size() + one.size() > kMaximumTitleBytes) break;
    out += one;
  }
  // A cut can leave a trailing space where the next word was.
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

void finalizeChapters(std::vector<Chapter>* chapters,
                      std::int64_t durationNanoseconds) {
  if (chapters == nullptr) return;
  std::erase_if(*chapters, [durationNanoseconds](const Chapter& c) {
    return c.startNanoseconds < 0 ||
           (durationNanoseconds > 0 && c.startNanoseconds >= durationNanoseconds);
  });
  // Stable, so the first title written for a start is the one kept.
  std::stable_sort(chapters->begin(), chapters->end(),
                   [](const Chapter& a, const Chapter& b) {
                     return a.startNanoseconds < b.startNanoseconds;
                   });
  chapters->erase(std::unique(chapters->begin(), chapters->end(),
                              [](const Chapter& a, const Chapter& b) {
                                return a.startNanoseconds == b.startNanoseconds;
                              }),
                  chapters->end());
  if (chapters->size() > kMaximumChapters) chapters->resize(kMaximumChapters);
}

int chapterIndexAt(const std::vector<double>& starts, double position) noexcept {
  if (!std::isfinite(position)) return -1;
  const auto after = std::upper_bound(starts.begin(), starts.end(),
                                      position + kStartToleranceSeconds);
  return static_cast<int>(after - starts.begin()) - 1;
}

int nextChapterIndex(const std::vector<double>& starts, double position) noexcept {
  if (!std::isfinite(position)) return -1;
  const auto after = std::upper_bound(starts.begin(), starts.end(),
                                      position + kStartToleranceSeconds);
  return after == starts.end() ? -1 : static_cast<int>(after - starts.begin());
}

int previousChapterIndex(const std::vector<double>& starts,
                         double position) noexcept {
  const int current = chapterIndexAt(starts, position);
  if (current < 0) return -1;
  if (position - starts[static_cast<std::size_t>(current)] >
      kPreviousRestartsAfterSeconds)
    return current;
  return std::max(0, current - 1);
}

}  // namespace wam::media::chapters
