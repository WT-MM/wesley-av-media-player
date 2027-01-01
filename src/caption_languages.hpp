#pragma once

#include <algorithm>
#include <iterator>
#include <string>
#include <string_view>

namespace wam {

struct CaptionLanguage {
  const char *code;
  const char *name;
};

// Every language Whisper transcribes, by the codes it takes (ISO 639-1 where
// there is one; "jw" is Whisper's own for Javanese), ordered by name.
inline constexpr CaptionLanguage kCaptionLanguages[] = {
    {"af", "Afrikaans"},   {"sq", "Albanian"},    {"am", "Amharic"},
    {"ar", "Arabic"},      {"hy", "Armenian"},    {"as", "Assamese"},
    {"az", "Azerbaijani"}, {"ba", "Bashkir"},     {"eu", "Basque"},
    {"be", "Belarusian"},  {"bn", "Bengali"},     {"bs", "Bosnian"},
    {"br", "Breton"},      {"bg", "Bulgarian"},   {"my", "Burmese"},
    {"yue", "Cantonese"},  {"ca", "Catalan"},     {"zh", "Chinese"},
    {"hr", "Croatian"},    {"cs", "Czech"},       {"da", "Danish"},
    {"nl", "Dutch"},       {"en", "English"},     {"et", "Estonian"},
    {"fo", "Faroese"},     {"fi", "Finnish"},     {"fr", "French"},
    {"gl", "Galician"},    {"ka", "Georgian"},    {"de", "German"},
    {"el", "Greek"},       {"gu", "Gujarati"},    {"ht", "Haitian Creole"},
    {"ha", "Hausa"},       {"haw", "Hawaiian"},   {"he", "Hebrew"},
    {"hi", "Hindi"},       {"hu", "Hungarian"},   {"is", "Icelandic"},
    {"id", "Indonesian"},  {"it", "Italian"},     {"ja", "Japanese"},
    {"jw", "Javanese"},    {"kn", "Kannada"},     {"kk", "Kazakh"},
    {"km", "Khmer"},       {"ko", "Korean"},      {"lo", "Lao"},
    {"la", "Latin"},       {"lv", "Latvian"},     {"ln", "Lingala"},
    {"lt", "Lithuanian"},  {"lb", "Luxembourgish"}, {"mk", "Macedonian"},
    {"mg", "Malagasy"},    {"ms", "Malay"},       {"ml", "Malayalam"},
    {"mt", "Maltese"},     {"mi", "Maori"},       {"mr", "Marathi"},
    {"mn", "Mongolian"},   {"ne", "Nepali"},      {"no", "Norwegian"},
    {"nn", "Norwegian Nynorsk"}, {"oc", "Occitan"}, {"ps", "Pashto"},
    {"fa", "Persian"},     {"pl", "Polish"},      {"pt", "Portuguese"},
    {"pa", "Punjabi"},     {"ro", "Romanian"},    {"ru", "Russian"},
    {"sa", "Sanskrit"},    {"sr", "Serbian"},     {"sn", "Shona"},
    {"sd", "Sindhi"},      {"si", "Sinhala"},     {"sk", "Slovak"},
    {"sl", "Slovenian"},   {"so", "Somali"},      {"es", "Spanish"},
    {"su", "Sundanese"},   {"sw", "Swahili"},     {"sv", "Swedish"},
    {"tl", "Tagalog"},     {"tg", "Tajik"},       {"ta", "Tamil"},
    {"tt", "Tatar"},       {"te", "Telugu"},      {"th", "Thai"},
    {"bo", "Tibetan"},     {"tr", "Turkish"},     {"tk", "Turkmen"},
    {"uk", "Ukrainian"},   {"ur", "Urdu"},        {"uz", "Uzbek"},
    {"vi", "Vietnamese"},  {"cy", "Welsh"},       {"yi", "Yiddish"},
    {"yo", "Yoruba"},
};

// What Apple's on-device Translation offers on macOS 26. Asking the system
// would load the framework to draw a menu; a language it adds later needs a
// line here, and one it does not have is refused when it is used.
inline constexpr CaptionLanguage kTranslationLanguages[] = {
    {"ar", "Arabic"},     {"zh", "Chinese (Simplified)"},
    {"zh-TW", "Chinese (Traditional)"},
    {"nl", "Dutch"},      {"en", "English"},     {"en-GB", "English (UK)"},
    {"fr", "French"},     {"de", "German"},      {"hi", "Hindi"},
    {"id", "Indonesian"}, {"it", "Italian"},     {"ja", "Japanese"},
    {"ko", "Korean"},     {"pl", "Polish"},      {"pt", "Portuguese"},
    {"ru", "Russian"},    {"es", "Spanish"},     {"th", "Thai"},
    {"tr", "Turkish"},    {"uk", "Ukrainian"},   {"vi", "Vietnamese"},
};

inline const CaptionLanguage *findLanguage(const CaptionLanguage *first,
                                           const CaptionLanguage *last,
                                           std::string_view code) noexcept {
  const auto found = std::find_if(
      first, last, [&](const auto &each) { return code == each.code; });
  return found == last ? nullptr : found;
}

// "Spanish" for "es", "Chinese (Traditional)" for "zh-TW"; the code itself for
// one in neither list.
inline std::string captionLanguageName(std::string_view code) {
  const auto *known = findLanguage(std::begin(kCaptionLanguages),
                                   std::end(kCaptionLanguages), code);
  if (!known)
    known = findLanguage(std::begin(kTranslationLanguages),
                         std::end(kTranslationLanguages), code);
  return known ? known->name : std::string(code);
}

inline bool appleTranslates(std::string_view code) noexcept {
  return findLanguage(std::begin(kTranslationLanguages),
                      std::end(kTranslationLanguages), code) != nullptr;
}

// "en" for "en-GB". Two codes with one base need no translation between them.
constexpr std::string_view baseLanguage(std::string_view code) noexcept {
  return code.substr(0, code.find('-'));
}

} // namespace wam
