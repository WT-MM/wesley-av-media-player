// Sidecar subtitle discovery (SubtitleSources::findSidecars): which files
// next to a video are attached, in what order. And which embedded track comes
// on by itself for someone who prefers closed captions and SDH.
#include "qt/subtitle_sources.hpp"

#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "support/expect.hpp"

namespace fs = std::filesystem;

namespace {

struct Track {
  const char *language;
  const char *label;
  bool forced = false;
};

// The label of the track accessiblePreferredId() picks, or "off".
std::string accessibleChoice(std::initializer_list<Track> tracks, const QStringList &languages) {
  std::vector<wam::qt::SubtitleSources::Source> list;
  for (const Track &track : tracks) {
    wam::qt::SubtitleSources::Source source;
    source.language = QString::fromLatin1(track.language);
    source.label = QString::fromLatin1(track.label);
    source.forcedFlag = track.forced;
    list.push_back(std::move(source));
  }
  wam::qt::SubtitleSources sources;
  sources.setEmbeddedTracks(std::move(list));
  const auto *chosen = sources.find(sources.accessiblePreferredId(languages));
  return chosen == nullptr ? "off" : chosen->label.toStdString();
}

void accessibleTracks() {
  const auto is = [](const std::string &got, const char *wanted, const char *why) {
    expect(got == wanted, std::string(why) + ": " + got);
  };
  const QStringList english{"en-US"}, spanish{"es-ES"}, japanese{"ja-JP"}, both{"de-DE", "en-US"};
  is(accessibleChoice({{"spa", "Spanish SDH"}, {"eng", "English"}}, english), "English",
     "a foreign SDH track does not beat the user's language");
  is(accessibleChoice({{"eng", "English"}, {"eng", "English SDH"}}, english), "English SDH",
     "SDH beats plain in the same language");
  is(accessibleChoice({{"spa", "Spanish SDH"}, {"fre", "French CC"}}, english), "off", "nothing but foreign tracks");
  is(accessibleChoice({{"eng", "English"}, {"spa", "Spanish"}}, spanish), "Spanish", "spa is Spanish");
  is(accessibleChoice({{"eng", "English"}, {"jpn", "Japanese"}}, japanese), "Japanese", "jpn is Japanese");
  is(accessibleChoice({{"eng", "English SDH"}, {"ger", "German"}}, both), "German", "the first language wins");
  is(accessibleChoice({{"spa", "Spanish"}, {"eng", "English CC"}}, both), "English CC", "then the second");
  is(accessibleChoice({{"und", "Commentary"}, {"und", "SDH"}}, english), "SDH", "an SDH track of unstated language");
  is(accessibleChoice({{"und", "SDH"}, {"eng", "English"}}, english), "English", "but only as a last resort");
  is(accessibleChoice({{"eng", "English (hearing impaired)", true}, {"eng", "Signs", true}}, english), "off",
     "never a forced track");
}

} // namespace

int main() {
  accessibleTracks();
  const fs::path folder = fs::temp_directory_path() /
                          ("wam-sidecars-" + std::to_string(std::random_device{}()));
  fs::create_directories(folder);
  for (const char *name : {"Movie.mkv", "movie.srt", "Movie.en.srt", "movie.pt-BR.vtt", "movie.forced.ass",
                           "movie.SDH.srt", "movie.part2.srt", "movie.extended.srt", "movie.en.txt",
                           "movie2.srt", "other.srt", "movie..srt"})
    std::ofstream(folder / name) << "x";
  fs::create_directory(folder / "movie.fr.srt");  // a directory, not a file

  std::vector<std::string> names;
  for (const fs::path &path : wam::qt::SubtitleSources::findSidecars(folder / "Movie.mkv"))
    names.push_back(path.filename().string());
  const std::vector<std::string> expected{"movie.srt", "Movie.en.srt", "movie.SDH.srt", "movie.forced.ass",
                                          "movie.pt-BR.vtt"};
  expect(names.size() == expected.size(), "exactly the language/flag-tagged sidecars, case-insensitively");
  std::vector<std::string> sortedTail(names.begin() + (names.empty() ? 0 : 1), names.end());
  std::vector<std::string> expectedTail(expected.begin() + 1, expected.end());
  std::sort(sortedTail.begin(), sortedTail.end());
  std::sort(expectedTail.begin(), expectedTail.end());
  expect(!names.empty() && names.front() == "movie.srt" && sortedTail == expectedTail,
         "the exact stem first, then the tagged ones");
  for (const char *tag : {"en", "eng", "pt-BR", "zh-Hans", "forced", "SDH", "cc", "hi", "default"})
    expect(wam::qt::SubtitleSources::isSidecarTag(QString::fromLatin1(tag)), std::string("tag ") + tag);
  for (const char *tag : {"", "e", "part2", "extended", "english", "en_US", "1080p", "en-"})
    expect(!wam::qt::SubtitleSources::isSidecarTag(QString::fromLatin1(tag)), std::string("not a tag ") + tag);
  expect(wam::qt::SubtitleSources::sameStem("/a/MOVIE.srt", "/b/movie.mkv"), "stems compare ignoring case");

  fs::remove_all(folder);
  if (failures != 0) {
    std::cerr << failures << " failure(s)\n";
    return 1;
  }
  std::cout << "sidecar_subtitles: ok\n";
  return 0;
}
