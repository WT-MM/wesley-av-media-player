// Sidecar subtitle discovery (SubtitleSources::findSidecars): which files
// next to a video are attached, in what order.
#include "qt/subtitle_sources.hpp"

#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "support/expect.hpp"

namespace fs = std::filesystem;

int main() {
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

  // Only an ordinary file is read, and never more than the size cap. A device
  // and a pipe report size 0, so the cap alone let them through: /dev/zero
  // was read without end and a pipe blocked the open.
  {
    wam::qt::SubtitleSources sources;
    QString error;
    const std::string cue = "1\n00:00:00,000 --> 00:00:10,000\nHello\n\n";
    std::ofstream(folder / "plain.srt") << cue;
    expect(sources.loadFileCues(folder / "plain.srt", &error), "an ordinary file loads");
    std::ofstream(folder / "large.srt") << cue;
    fs::resize_file(folder / "large.srt", 16 * 1024 * 1024 + 1);
    expect(!sources.loadFileCues(folder / "large.srt", &error) && error.contains(QStringLiteral("too large")),
           "a file over the cap is refused");
#ifndef _WIN32
    fs::create_symlink(folder / "plain.srt", folder / "link.srt");
    expect(sources.loadFileCues(folder / "link.srt", &error), "so does a link to one");
    alarm(20);  // without the check both of these never return
    expect(mkfifo((folder / "pipe.srt").c_str(), 0600) == 0, "a pipe is made");
    expect(!sources.loadFileCues(folder / "pipe.srt", &error) && error.contains(QStringLiteral("ordinary file")),
           "a pipe is refused");
    fs::create_symlink("/dev/zero", folder / "device.srt");
    expect(!sources.loadFileCues(folder / "device.srt", &error) && error.contains(QStringLiteral("ordinary file")),
           "a device is refused");
    alarm(0);
#endif
  }

  fs::remove_all(folder);
  if (failures != 0) {
    std::cerr << failures << " failure(s)\n";
    return 1;
  }
  std::cout << "sidecar_subtitles: ok\n";
  return 0;
}
