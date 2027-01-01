// Sidecar subtitle discovery (SubtitleSources::findSidecars): which files
// next to a video are attached, in what order. And which embedded track comes
// on by itself for someone who prefers closed captions and SDH.
#include "qt/subtitle_sources.hpp"

#include <QCoreApplication>

#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "support/expect.hpp"
#include "support/indexed_film.hpp"
#include "support/process_wait.hpp"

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

// A track inside a film is shown from the film's index at once. What the index
// left out is added later, and what is on screen stays there meanwhile.
void embeddedTrack(const fs::path &folder) {
  using wam::qt::SubtitleSources;
  const auto write = [&](const char *name, const IndexedFilm &shape) {
    const Bytes film = indexedFilm(shape);
    std::ofstream(folder / name, std::ios::binary)
        .write(reinterpret_cast<const char *>(film.data()), static_cast<std::streamsize>(film.size()));
    SubtitleSources::Source source;
    source.matroskaTrack = 2;
    source.filePath = folder / name;
    return source;
  };
  SubtitleSources sources;
  const auto finish = [&] {
    expect(waitUntil([&] { QCoreApplication::processEvents(); return !sources.loading(); },
                     std::chrono::seconds(10)), "the track is read to its end");
  };
  const auto named = [](std::size_t caption) { return caption % 3 != 1; };
  auto lines = write("lines.mkv", {.named = named, .count = {}});
  lines.codec = wam::media::subtitles::TextCodec::SubRip;
  auto pictures = write("pictures.mkv", {.named = named, .count = {}, .codec = "S_HDMV/PGS",
                                         .captionTimes = {1'000, 2'000, 3'000},
                                         .payload = [](std::size_t caption) {
                                           return caption % 3 == 2 ? pgsPicture() : pgsClear();
                                         }});
  pictures.bitmapCodec = wam::media::subtitles::BitmapCodec::HdmvPgs;
  sources.setEmbeddedTracks({lines, pictures});
  const int linesId = sources.sources()[0].id, picturesId = sources.sources()[1].id;

  int changes = 0;
  bool shown = true;
  std::string early;
  const auto watch = QObject::connect(&sources, &SubtitleSources::cuesChanged, [&] {
    if (!sources.hasCues())
      return;
    if (++changes == 1)
      early = sources.textAt(6.2).toStdString();
    shown = shown && sources.textAt(8.2) == QStringLiteral("5");
  });
  sources.beginNativeLoad(linesId);
  finish();
  expect(changes == 2 && early == "3", "the captions of the index come before the walk ends");
  expect(sources.textAt(6.2) == QStringLiteral("4"), "the walk adds what the index left out");
  expect(shown, "a caption on screen stays through the change");
  QObject::disconnect(watch);

  // Each step of the load brings another track object. A picture that stands
  // stays, and is not drawn again.
  bool stood = false, gone = false;
  quint64 pictures_drawn = 0;
  const auto look = [&] {
    const auto &frame = sources.bitmapFrameAt(8.2);
    gone = gone || (stood && !frame.visible);
    stood = stood || frame.visible;
    pictures_drawn = frame.serial;
  };
  const auto watchPictures = QObject::connect(&sources, &SubtitleSources::cuesChanged, look);
  for (int i = 0; i < 10; ++i) {
    stood = false;
    sources.beginNativeLoad(picturesId, 8.2);
    expect(waitUntil([&] { QCoreApplication::processEvents(); look(); return stood && !sources.loading(); },
                     std::chrono::seconds(10)), "the picture comes and the track is read to its end");
  }
  expect(!gone && pictures_drawn == 10, "a picture on screen stays through the load, drawn once");
  QObject::disconnect(watchPictures);
  const auto comes = [](SubtitleSources &from, double at) {
    return waitUntil([&] { QCoreApplication::processEvents(); return from.bitmapFrameAt(at).visible; },
                     std::chrono::seconds(5));
  };
  const auto idle = [] {  // long enough to draw whatever is wanted
    for (int i = 0; i < 20; ++i) {
      QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  };
  // Pictures from the third second of each Cluster to the first of the next.
  expect(!sources.bitmapFrameAt(23.2).visible, "a seek does not wait for the picture");
  expect(comes(sources, 23.2), "which comes when it is drawn");
  idle();
  expect(!sources.bitmapFrameAt(26.1).visible, "it goes when it is taken away");
  expect(sources.bitmapFrameAt(25.9).visible && !sources.bitmapFrameAt(26.1).visible,
         "and is still there for a step back");
  idle();
  expect(sources.bitmapFrameAt(28.1).visible, "the next is there the moment it is due");
  const quint64 serial = sources.bitmapFrameAt(28.1).serial;
  expect(sources.bitmapFrameAt(30.0).serial == serial, "and is not drawn again");
  expect(!sources.bitmapFrameAt(26.2).visible && sources.bitmapFrameAt(28.1).visible,
         "a step back and forth waits for nothing");
  expect(!sources.bitmapFrameAt(3.2).visible, "the old picture does not stay after a seek");

  // Another window has its own track, file and pictures.
  {
    auto shifted = write("other.mkv", {.count = {}, .codec = "S_HDMV/PGS",
                                       .payload = [](std::size_t caption) {
                                         return caption % 3 == 2 ? pgsClear() : pgsPicture();
                                       }});
    shifted.bitmapCodec = wam::media::subtitles::BitmapCodec::HdmvPgs;
    SubtitleSources other;
    other.setEmbeddedTracks({shifted});
    other.beginNativeLoad(other.sources()[0].id);
    expect(comes(other, 6.2) && comes(sources, 8.2), "two windows show their own pictures");
    idle();
    expect(!other.bitmapFrameAt(8.2).visible && !sources.bitmapFrameAt(6.2).visible, "each at its own time");

    // The file is not what it was: no picture from it, and one word about it.
    int complaints = 0;
    QObject::connect(&other, &SubtitleSources::loadFailed, [&] { ++complaints; });
    std::ofstream(shifted.filePath, std::ios::binary | std::ios::app) << "more";
    for (const double at : {41.2, 46.2, 51.2}) {
      (void)other.bitmapFrameAt(at);
      idle();
      expect(!other.bitmapFrameAt(at).visible, "a picture that cannot be read is not shown");
    }
    expect(complaints == 1, "and that is said once");
  }

  // Another choice, made while a track is still being read, wins.
  const int plainId = sources.addFileSource(folder / "plain.srt", SubtitleSources::Origin::External, {}, 0);
  QObject::connect(&sources, &SubtitleSources::cuesChanged, [&, chosen = false]() mutable {
    if (sources.hasCues() && !std::exchange(chosen, true))
      sources.beginNativeLoad(plainId);
  });
  sources.beginNativeLoad(linesId);
  finish();
  expect(sources.textAt(1.0) == QStringLiteral("Hello"), "the newest choice is the one that is read");
}

} // namespace

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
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

  // Only an ordinary file is read, and never more than the size cap. A device
  // and a pipe report size 0, so the cap alone let them through: /dev/zero
  // was read without end and a pipe blocked the open.
  {
    wam::qt::SubtitleSources sources;
    QString error;
    QObject::connect(&sources, &wam::qt::SubtitleSources::loadFailed,
                     [&error](const QString &reason) { error = reason; });
    const auto loads = [&](const fs::path &path) {
      error.clear();
      sources.beginNativeLoad(sources.addFileSource(path, wam::qt::SubtitleSources::Origin::External, {}, 0));
      expect(waitUntil([&] { QCoreApplication::processEvents(); return !sources.loading(); },
                       std::chrono::seconds(10)), "the read finishes");
      return error.isEmpty() && sources.hasCues();
    };
    const std::string cue = "1\n00:00:00,000 --> 00:00:10,000\nHello\n\n";
    std::ofstream(folder / "plain.srt") << cue;
    QString notice;
    QObject::connect(&sources, &wam::qt::SubtitleSources::loadNotice,
                     [&notice](const QString &text) { notice = text; });
    expect(loads(folder / "plain.srt") && notice.isEmpty(), "an ordinary file loads");
    {
      std::ofstream many(folder / "many.srt");
      for (std::size_t i = 0; i <= wam::media::subtitles::kMaximumCues; ++i)
        many << cue;
    }
    expect(loads(folder / "many.srt") && notice.contains(QStringLiteral("too large")),
           "text past the cue limit says that it is cut short");
    std::ofstream(folder / "large.srt") << cue;
    fs::resize_file(folder / "large.srt", 16 * 1024 * 1024 + 1);
    expect(!loads(folder / "large.srt") && error.contains(QStringLiteral("too large")),
           "a file over the cap is refused");
    embeddedTrack(folder);
#ifndef _WIN32
    fs::create_symlink(folder / "plain.srt", folder / "link.srt");
    expect(loads(folder / "link.srt"), "so does a link to one");
    alarm(20);  // without the check both of these never return
    expect(mkfifo((folder / "pipe.srt").c_str(), 0600) == 0, "a pipe is made");
    expect(!loads(folder / "pipe.srt") && error.contains(QStringLiteral("ordinary file")),
           "a pipe is refused");
    fs::create_symlink("/dev/zero", folder / "device.srt");
    expect(!loads(folder / "device.srt") && error.contains(QStringLiteral("ordinary file")),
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
